/* Use the format-aware get_light defined below (samples the correct source_*
 * bucket per lightmap format) instead of map_sampling.glsl's RGB565-only one. */
#define LIGHTMAP_FORMAT_AWARE 1
#include "map_sampling.glsl"

layout(location = 0) in FragData {
    vec3 position;
    vec2 tex;
    vec3 tangent;
    vec3 binormal;
    vec3 normal;
    vec2 light_tex;
    flat int instanceId;
} frag;

#ifndef USE_TEXTURE_3D
#define USE_TEXTURE_3D 1
#endif

layout(location = 10, binding = 0) uniform sampler2DArray source_bc1;
layout(location = 11, binding = 1) uniform sampler2DArray source_bc2;
layout(location = 12, binding = 2) uniform sampler2DArray source_bc3;
layout(location = 13, binding = 3) uniform sampler2DArray source_rgb565;
// lightmap
layout(location = 15, binding = 5) uniform sampler2DArray source_r8;
layout(location = 16, binding = 6) uniform sampler2DArray source_rg8;
layout(location = 17, binding = 7) uniform sampler2DArray source_rgba4;
layout(location = 18, binding = 8) uniform sampler2DArray source_rgba8;
#if USE_TEXTURE_3D == 1
layout(location = 34, binding = 13) uniform sampler3D source_rg8_3d;
#endif

#if USE_REFLECTIONS == 1 && USE_ARRAY_CUBEMAP == 1
layout(location = 19, binding = 9) uniform samplerCubeArray source_cube_bc1;
layout(location = 20, binding = 10) uniform samplerCubeArray source_cube_rgb565;
layout(location = 30, binding = 11) uniform samplerCubeArray source_cube_rgba8;
#elif USE_REFLECTIONS == 1
layout(location = 19, binding = 12) uniform samplerCube source_cube;
#endif

layout(location = 21) uniform vec3 camera_position;
layout(location = 22) uniform float time;

/* A live mirror: the plane its own pass is clipped at (zero elsewhere), and
 * 1/screen size with z set once its reflection is drawn */
layout(location = 36) uniform vec4 mirror_plane;
layout(location = 37) uniform vec4 mirror_screen;
/* Off where the mirror and SSR samplers would not fit beside the rest; a
 * constant so the driver drops them and they do not count */
layout(constant_id = 2) const bool SCREEN_SAMPLERS = true;
/* Off where BC1-3 are decoded into the RGBA8 bucket */
layout(constant_id = 3) const bool BC_SAMPLERS = true;
/* Off where any discard turns off early Z for the whole draw (Adreno 3xx);
 * mirrors are not drawn there */
layout(constant_id = 4) const bool MIRROR_CLIP = true;
/* On where there is no hardware BCn: ETC2 is bound in BC1's and BC3's place,
 * and ETC2 RGB cube maps in the BC1 cube array's */
layout(constant_id = 5) const bool ETC2_SAMPLERS = false;
layout(location = 35, binding = 18) uniform sampler2D mirror_map;
/* Screen-space reflections from the last frame's opaque world: its colour,
 * depth and view-projection; x of ssr_params turns them on, y is 1 for
 * clip-control 0..1 depth */
layout(location = 38) uniform mat4 ssr_prev_camera;
layout(location = 42) uniform vec4 ssr_params;
layout(location = 43, binding = 19) uniform sampler2D ssr_color;
layout(location = 44, binding = 20) uniform sampler2D ssr_depth;
/* A flashlight's projected texture: the +X face of its cube map */
layout(location = 45, binding = 21) uniform sampler2D gel_map;
/* TexturePack: height (r) and cone step (g) maps, one layer per bitmap; off
 * with SCREEN_SAMPLERS */
layout(location = 46, binding = 22) uniform sampler2DArray parallax_maps;

/* The last frame's surface the reflected ray meets, by marching it in world
 * space and checking each step against that frame's depth; alpha is how
 * much to trust it, fading at the screen's edges and with distance */
vec4 screen_reflection(vec3 origin, vec3 dir, float clearance)
{
    if(!SCREEN_SAMPLERS || ssr_params.x < 0.5)
        return vec4(0.0);
    /* A ray into the actual surface (map normals can disagree with it) only
     * finds what is behind it */
    vec3 facing = normalize(cross(dFdx(origin), dFdy(origin)));
    if(dot(facing, camera_position - origin) < 0.0)
        facing = -facing;
    float leave = dot(dir, facing);
    if(leave <= 0.0)
        return vec4(0.0);
    const int   STEPS     = 24;
    const float THICKNESS = 0.4; /* wu a hit may lie behind the ray */
    float       stride    = 0.15;
    vec3        p         = origin + dir * 0.05;
    for(int i = 0; i < STEPS; i++)
    {
        p += dir * stride;
        stride *= 1.25;
        vec4 clip = ssr_prev_camera * vec4(p, 1.0);
        if(clip.w <= 0.0)
            break;
        vec3 ndc = clip.xyz / clip.w;
        vec2 uv  = ndc.xy * 0.5 + 0.5;
        if(any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
            break;
        float ray_depth   = ssr_params.y > 0.5 ? ndc.z : ndc.z * 0.5 + 0.5;
        float scene_depth = texture(ssr_depth, uv).r;
        /* Reversed depth: larger is nearer, 0 is the sky */
        if(scene_depth <= 0.0 || scene_depth <= ray_depth)
            continue;
        /* How far in front of the ray the surface is, in wu */
        float scene_w = clip.w * ray_depth / scene_depth;
        if(clip.w - scene_w > THICKNESS + stride || distance(p, origin) < clearance)
            continue;
        vec2  edge = min(uv, 1.0 - uv);
        float fade = clamp(min(edge.x, edge.y) * 10.0, 0.0, 1.0) * (1.0 - float(i) / float(STEPS)) *
                     smoothstep(0.0, 0.15, leave);
        return vec4(texture(ssr_color, uv).rgb, fade);
    }
    return vec4(0.0);
}
/* The screen's reflection in place of the cube map's, at no more than the
 * cube's brightness: materials are tuned to their dim stand-in cubes, and the
 * lit scene at that strength reads as a mirror */
vec3 with_screen_reflection(vec3 cube, vec4 screen)
{
    const vec3 LUMA  = vec3(0.299, 0.587, 0.114);
    float      scale = min(1.0, dot(cube, LUMA) / max(dot(screen.rgb, LUMA), 1e-3));
    return mix(cube, screen.rgb * scale, screen.a);
}

// TODO: Add constant fallback on release mode
layout(location = 31) uniform int render_flags;

#ifndef USE_SHADOWS
#define USE_SHADOWS 1
#endif
#if USE_SHADOWS == 1
#define CSM_BINDING 15
#define CSM_OCCLUDER_BINDING 16
#define CSM_OCCLUDER_TILES_BINDING 17
#include "cascaded_shadows.glsl"
#endif

#include "render_flags.glsl"

const uint MATERIAL_FLAG_INTERIOR        = 0x10000u;

struct LightProperties
{
    vec4 light_direction;
    vec4 light_color;
};

struct FogProperties
{
    vec4 indoor_color;
    vec4 indoor_ambient;
    vec4 outdoor_color;
    vec4 outdoor_ambient;
    vec4 distances;
};

const int MAX_WORLD_LIGHTS = 8;
const int MAX_POINT_LIGHTS = 32;
const int MAX_FOG_VOLUMES  = 4;
const int MAX_FOG_PLANES   = 1;

/* Planar fog: behind every plane, denser with depth and distance seen */
struct FogVolume
{
    vec4 color;  /* rgb, max density */
    vec4 params; /* opaque distance, opaque depth, plane count, flags */
    vec4 planes[MAX_FOG_PLANES]; /* normal, distance */
};

struct PointLight
{
    vec4 position;  /* xyz, w = radius */
    vec4 color;     /* rgb, w = cos of the falloff angle */
    vec4 direction; /* xyz, w = cos of the cutoff angle, -1 = all ways */
    vec4 gel;       /* x = 1 where it projects gel_map */
};

#if USE_MODEL_SHADERS == 1
/* Same block as scenery_common.glsl: the lightmap under the object */
struct InstanceData {
    mat4 transform;
    int  bone_base;
    int  light_layer;
    uint light_uv;
    uint light_dir;
    uvec2 cut_bones; /* clipped away: a player's own body above its legs */
    float inflate;
    uint  cut_padding;
    uvec4 change_colors; /* the object's own A..D, rgb8 with bit 24 set */
};

layout(binding = 0, std140) uniform MatrixStore
{
    InstanceData data[BLOCK_INSTANCES];
} matrices;
#endif

layout(binding = 2, std140) uniform WorldProperties
{
    LightProperties lighting[MAX_WORLD_LIGHTS];
    FogProperties fog;
    PointLight points[MAX_POINT_LIGHTS];
    vec4 point_count;
    FogVolume fogs[MAX_FOG_VOLUMES];
    vec4 key_lights[2]; /* The way to the main light outdoors, and indoors */
} world;

/* How far behind every plane of the volume: inside where positive */
float fog_depth(in FogVolume v, vec3 p)
{
    float depth = 1e9;
    int   count = int(v.params.z);
    for(int i = 0; i < MAX_FOG_PLANES; i++)
        if(i < count)
            depth = min(depth, v.planes[i].w - dot(v.planes[i].xyz, p));
    return depth;
}

/* Fog along the eye's line to a point: the part of it inside the volume,
 * cut exactly by its planes so the fog stays put as the eye moves; its
 * deepest point sets the density, its length how much of it is reached */
float planar_fog(in FogVolume v, vec3 eye, vec3 p)
{
    vec3  dir   = p - eye;
    float t0    = 0.0;
    float t1    = 1.0;
    int   count = int(v.params.z);
    for(int i = 0; i < MAX_FOG_PLANES; i++)
        if(i < count)
        {
            float d0 = v.planes[i].w - dot(v.planes[i].xyz, eye);
            float dd = -dot(v.planes[i].xyz, dir);
            if(abs(dd) < 1e-6)
            {
                if(d0 <= 0.0)
                    return 0.0;
            }
            else if(dd > 0.0)
                t0 = max(t0, -d0 / dd);
            else
                t1 = min(t1, -d0 / dd);
        }
    if(t1 <= t0)
        return 0.0;
    float deepest = max(
        fog_depth(v, eye + dir * t0),
        max(fog_depth(v, eye + dir * t1), fog_depth(v, eye + dir * (t0 + t1) * 0.5)));
    float path = length(dir) * (t1 - t0);
    return v.color.w * min(max(deepest, 0.0) / max(v.params.y, 1e-3), 1.0) *
           clamp(path / max(v.params.x, 1e-3), 0.0, 1.0);
}

/* Fog on the sky: the eye's ray through the volume, out to infinity */
float planar_fog_sky(in FogVolume v, vec3 eye, vec3 dir)
{
    float t0    = 0.0;
    float t1    = 1e5;
    int   count = int(v.params.z);
    for(int i = 0; i < MAX_FOG_PLANES; i++)
        if(i < count)
        {
            float d0 = v.planes[i].w - dot(v.planes[i].xyz, eye);
            float dd = -dot(v.planes[i].xyz, dir);
            if(abs(dd) < 1e-6)
            {
                if(d0 <= 0.0)
                    return 0.0;
            }
            else if(dd > 0.0)
                t0 = max(t0, -d0 / dd);
            else
                t1 = min(t1, -d0 / dd);
        }
    if(t1 <= t0)
        return 0.0;
    float deepest = max(
        fog_depth(v, eye + dir * t0),
        max(fog_depth(v, eye + dir * t1), fog_depth(v, eye + dir * (t0 + t1) * 0.5)));
    return v.color.w * min(deepest / max(v.params.y, 1e-3), 1.0) *
           clamp((t1 - t0) / max(v.params.x, 1e-3), 0.0, 1.0);
}

/* Dynamic lights: explosions, muzzle flashes, plasma */
vec3 point_lighting(vec3 position, vec3 normal)
{
    vec3 sum   = vec3(0);
    int  count = int(world.point_count.x);
    for(int i = 0; i < MAX_POINT_LIGHTS; i++)
    {
        if(i >= count)
            break;
        vec4  pl   = world.points[i].position;
        vec3  d    = pl.xyz - position;
        if(dot(d, d) >= pl.w * pl.w || dot(normal, d) <= 0.0)
            continue;
        float dist = length(d);
        float att  = clamp(1.0 - dist / max(pl.w, 0.001), 0.0, 1.0);
        float ndl  = max(dot(normal, d / max(dist, 0.0001)), 0.0);
        vec4  spot = world.points[i].direction;
        /* A spot (a flashlight) carries its whole radius; a flash fades fast */
        float fall = att * att;
        if(spot.w > -0.99)
        {
            float r    = dist / max(pl.w, 0.001);
            vec3  ray  = -d / max(dist, 0.0001);
            float ahead = dot(ray, spot.xyz);
            fall = clamp(1.0 - r * r, 0.0, 1.0) *
                   smoothstep(spot.w, max(world.points[i].color.a, spot.w + 0.001), ahead);
            /* Nothing past the walls its beam meets */
            float reach = world.points[i].gel.y;
            if(reach > 0.0)
                fall *= 1.0 - smoothstep(reach + 0.1, reach + 0.6, dist * ahead);
            /* The gel is round, so any basis across the beam will do */
            if(SCREEN_SAMPLERS && world.points[i].gel.x > 0.5 && ahead > 0.0)
            {
                vec3 side = normalize(cross(spot.xyz, abs(spot.z) < 0.99 ? vec3(0, 0, 1) : vec3(1, 0, 0)));
                vec3 up   = cross(side, spot.xyz);
                vec2 uv   = 0.5 + 0.5 * vec2(dot(ray, side), dot(ray, up)) / ahead;
                fall *= texture(gel_map, uv).r;
            }
        }
        sum += world.points[i].color.rgb * fall * ndl;
    }
    return sum;
}

const uint INTERIOR_LIGHTING = 0u;
const uint EXTERIOR_LIGHTING = 1u;

mat3 tbn_matrix()
{
    return mat3(frag.tangent, frag.binormal, frag.normal);
}

vec3 view_direction()
{
    return normalize(transpose(tbn_matrix()) * (camera_position - frag.position));
}
vec3 world_key_light()
{
    return world.key_lights[(render_flags & RENDER_FLAG_INTERIOR) != 0 ? 1 : 0].xyz;
}

vec3 light_direction()
{
    /* A space with no key light (c20's interiors): light from straight on,
     * not a normalised zero that floors the bump shading */
    vec3 key = world_key_light();
    if(dot(key, key) < 1e-8)
        return vec3(0, 0, 1);
    return normalize(transpose(tbn_matrix()) * key);
}

/* Coordinates and gradients for one map fetch. Worked out once per sample so
 * the per-format branches below only differ in the texture they read. */
struct MapCoord
{
    vec3 tc;
    vec2 dx;
    vec2 dy;
};

MapCoord map_coord(in uint map_id, in int layer, in vec2 offset, in Material mat)
{
    vec2 uvscale = mat.maps[map_id].uv_scale;
    vec2 adjust  = vec2(
        uvscale.x != 0.0 ? offset.x / uvscale.x : offset.x,
        uvscale.y != 0.0 ? offset.y / uvscale.y : offset.y);

    vec2 scale = mat.maps[map_id].atlas_scale;
    vec2 uv    = (frag.tex + adjust) * uvscale;
    vec2 grad  = scale * exp2(mat.maps[map_id].bias);

    MapCoord c;
    c.tc = vec3((uv - floor(uv)) * scale + mat.maps[map_id].atlas_offset,
                layer & 0xFFFF);
    c.dx = dFdx(uv) * grad;
    c.dy = dFdy(uv) * grad;
    return c;
}

vec4 fetch_map(in sampler2DArray sampler, in MapCoord c)
{
    if(g_min_lod >= 0.0)
    {
        vec2  size      = vec2(textureSize(sampler, 0).xy);
        float footprint = max(length(c.dx * size), length(c.dy * size));
        float k         = max(1.0, exp2(g_min_lod) / max(footprint, 1e-6));
        c.dx *= k;
        c.dy *= k;
    }
    return textureGrad(sampler, c.tc, c.dx, c.dy);
}

const uint TEX_BC1    = 1u;
const uint TEX_BC2    = 2u;
const uint TEX_BC3    = 3u;
const uint TEX_RGB565 = 4u;
const uint TEX_R8     = 5u;
const uint TEX_RG8    = 6u;
const uint TEX_RGBA4  = 7u;
const uint TEX_RGBA8  = 8u;
/* Xbox luminance/alpha semantics stored in R8/RG8 buckets */
const uint TEX_A8     = 9u;  /* 000A */
const uint TEX_Y8     = 10u; /* LLL1 */
const uint TEX_AY8    = 11u; /* LLLL */
const uint TEX_A8Y8   = 12u; /* LLLA (r=L, g=A) */
const uint TEX_ETC2_RGB  = 13u;
const uint TEX_ETC2_RGBA = 14u;
const uint TEX_A8Y8_3D   = 15u; /* LLLA volume */

vec4 get_color_explicit_with_offset(in uint map_id, in int tex_id, in vec2 offset, in Material mat)
{
    if(tex_id == -1)
        return vec4(1.0);

    uint     source = uint(tex_id) >> 24;
    MapCoord c      = map_coord(map_id, tex_id, offset, mat);
    if(BC_SAMPLERS && source == TEX_BC1)
        return fetch_map(source_bc1, c);
    else if(BC_SAMPLERS && source == TEX_BC2)
        return fetch_map(source_bc2, c);
    else if(BC_SAMPLERS && source == TEX_BC3)
        return fetch_map(source_bc3, c);
    else if(source == TEX_R8)
        return fetch_map(source_r8, c);
    else if(source == TEX_RG8)
        return fetch_map(source_rg8, c);
    else if(source == TEX_A8)
        /* D3D A8 samples RGB as 1 (white), alpha from the texture — the
         * cloud mask multiplies onto the cloud color this way. */
        return vec4(1, 1, 1, fetch_map(source_r8, c).r);
    else if(source == TEX_Y8)
        return vec4(vec3(fetch_map(source_r8, c).r), 1);
    else if(source == TEX_AY8)
    {
        float l = fetch_map(source_r8, c).r;
        return vec4(vec3(l), l);
    }
    else if(source == TEX_A8Y8)
    {
        vec2 la = fetch_map(source_rg8, c).rg;
        return vec4(vec3(la.r), la.g);
    }
    else if(source == TEX_RGB565)
        return fetch_map(source_rgb565, c).bgra;
    else if(source == TEX_RGBA4)
        return fetch_map(source_rgba4, c).bgra;
    else if(source == TEX_RGBA8)
        return fetch_map(source_rgba8, c).bgra;
    else if(ETC2_SAMPLERS && source == TEX_ETC2_RGB)
        return fetch_map(source_bc1, c);
    else if(ETC2_SAMPLERS && source == TEX_ETC2_RGBA)
        return fetch_map(source_bc3, c);
    return vec4(vec3(1), 1);
}

/* A volume sampled through space by `at`; a flat map falls back to its
 * plane, scrolled the same way */
vec4 get_color_volume(in uint map_id, in vec3 at, in vec3 offset, in Material mat)
{
    int tex_id = mat.maps[map_id].layer;
#if USE_TEXTURE_3D == 1
    if(tex_id != -1 && (uint(tex_id) >> 24) == TEX_A8Y8_3D)
    {
        /* A volume is its own texture, not an atlas tile: plain repeat */
        vec3 st = at * mat.maps[map_id].uv_scale.x + offset;
        vec2 la = texture(source_rg8_3d, st).rg;
        return vec4(vec3(la.r), la.g);
    }
#endif
    return get_color_explicit_with_offset(map_id, tex_id, offset.xy, mat);
}

vec4 get_color_with_offset(in uint map_id, in vec2 offset, in Material mat)
{
    int tex_id = mat.maps[map_id].layer;
    return get_color_explicit_with_offset(map_id, tex_id, offset, mat);
}

vec4 get_color(in uint map_id, in Material mat)
{
    return get_color_with_offset(map_id, vec2(0), mat);
}

vec4 get_color_explicit(in uint map_id, in int layer, in Material mat)
{
    return get_color_explicit_with_offset(map_id, layer, vec2(0), mat);
}

#if USE_LIGHTMAPS == 1
/* Format-aware lightmap fetch: the lightmap's format is encoded in the high
 * byte of its layer (same scheme as get_color). Stock maps use RGB565
 * lightmaps; HD/Refined maps store them as RGBA8. Sample the matching bucket
 * instead of the old hardcoded RGB565-only `lightmaps` sampler. */
vec4 get_light(in Material mat, in vec2 light_tex)
{
    vec2 light_scale  = mat.lightmap.atlas_scale;
    vec2 light_offset = mat.lightmap.atlas_offset;
    int  tex_id       = mat.lightmap.layer;
    vec2 uv           = light_tex * light_scale + light_offset;
    int  layer        = tex_id & 0xFFFF;
    uint source       = uint(tex_id) >> 24;

    if(source == 0u)
        return vec4(1.0);
    if(source == TEX_RGBA8)
        return texture(source_rgba8, vec3(uv, layer), -100.0).bgra;
    return texture(source_rgb565, vec3(uv, layer), -100.0);
}
#endif

#if USE_REFLECTIONS == 1
vec3 world_to_cube(in vec3 v)
{
    if((render_flags & RENDER_FLAG_CUBE_YAW) != 0)
        v = vec3(v.y, -v.x, v.z);
    return vec3(-v.y, v.z, v.x);
}

vec4 get_cube_color(in vec3 world_dir, in Material mat)
{
    vec3 tex_coord = world_to_cube(world_dir);
#if USE_ARRAY_CUBEMAP == 1
    int tex_id = mat.lightmap.reflection;
    uint source = tex_id >> 24;
    if(BC_SAMPLERS && source == TEX_BC1)
        return get_cube_map(source_cube_bc1, tex_coord, mat);
    else if(ETC2_SAMPLERS && source == TEX_ETC2_RGB)
        return get_cube_map(source_cube_bc1, tex_coord, mat);
    else if(source == TEX_RGB565)
        return get_cube_map(source_cube_rgb565, tex_coord, mat);
    else if(source == TEX_RGBA8)
        return get_cube_map(source_cube_rgba8, tex_coord, mat);
    else
        return vec4(1);
#else
    return get_cube_map(source_cube, tex_coord, mat);
#endif
}
#else
vec4 get_cube_color(in vec3 tex_coord, in Material mat)
{
    return vec4(1);
}
#endif

vec4 get_bump(in uint map_id, in vec2 offset, in Material mat)
{
    vec3 normal =
        normalize(get_color_with_offset(map_id, offset, mat).rgb * 2.0 - 1.0);
    return vec4(normal, dot(normal, light_direction()));
}

const uint base_map_id      = 0u;

/* How deep the lowest height lies, in tiles of the height map */
const float PARALLAX_BUMP_DEPTH   = 0.035;
const float PARALLAX_DETAIL_DEPTH = 0.05;

/* 1 up close, falling to 0 once a texel of the height map spans a few pixels'
 * worth of minification, where the march only adds shimmer */
float parallax_fade(in vec2 uv)
{
    if(!SCREEN_SAMPLERS)
        return 0.0;
    float texels = max(length(dFdx(uv)), length(dFdy(uv))) * float(textureSize(parallax_maps, 0).x);
    return 1.0 - smoothstep(1.0, 3.0, log2(max(texels, 1e-4)));
}

vec2 parallax_texel(in float layer, in vec2 uv, in vec2 dx, in vec2 dy)
{
    if(!SCREEN_SAMPLERS)
        return vec2(1.0);
    return textureGrad(parallax_maps, vec3(uv, layer), dx, dy).rg;
}

/* The surface's uv frame from screen derivatives, so it needs no vertex
 * tangents: t along +u, b along +v */
void parallax_frame(out vec3 t, out vec3 b, out vec3 n)
{
    vec3 dp1 = dFdx(frag.position), dp2 = dFdy(frag.position);
    vec2 duv1 = dFdx(frag.tex), duv2 = dFdy(frag.tex);
    n = normalize(frag.normal);
    vec3 dp2perp = cross(dp2, n), dp1perp = cross(n, dp1);
    t = normalize(dp2perp * duv1.x + dp1perp * duv2.x);
    b = normalize(dp2perp * duv1.y + dp1perp * duv2.y);
}

/* How far u and v each go over the surface, the denser as 1: a wide texture
 * on a square of wall shifts less along its length */
vec2 parallax_aspect()
{
    vec3 dp1 = dFdx(frag.position), dp2 = dFdy(frag.position);
    vec2 duv1 = dFdx(frag.tex), duv2 = dFdy(frag.tex);
    vec3 n = normalize(frag.normal);
    vec3 dp2perp = cross(dp2, n), dp1perp = cross(n, dp1);
    vec2 density = vec2(
        length(dp2perp * duv1.x + dp1perp * duv2.x), length(dp2perp * duv1.y + dp1perp * duv2.y));
    return density / max(max(density.x, density.y), 1e-12);
}

#if USE_NORMALMAP == 1
/* A TexturePack normal map, in world space by the frame above */
vec3 pack_normal(in uint map_id, in vec2 offset, in Material mat)
{
    vec3 t, b, n;
    parallax_frame(t, b, n);
    vec2 xy = get_color_with_offset(map_id, offset, mat).ra * 2.0 - 1.0;
    /* The atlas stops at its third level; past it bumps average out */
    vec2  uv        = frag.tex * mat.maps[map_id].uv_scale;
    vec2  texels    = vec2(textureSize(source_rg8, 0).xy) * mat.maps[map_id].atlas_scale;
    float footprint = max(length(dFdx(uv) * texels), length(dFdy(uv) * texels));
    xy *= min(1.0, 4.0 / max(footprint, 1e-4));
    return normalize(t * xy.x + b * xy.y + n * sqrt(max(1.0 - dot(xy, xy), 0.0)));
}
#endif

/* Where the view ray first meets one height map, as an offset in its uv;
 * each step jumps as far as the cone over the current texel allows, and far
 * enough that the last one reaches the bottom */
vec2 parallax_cone(in float layer, in vec2 uv, in vec3 view, in float depth, in float cone_max, out float height)
{
    vec2  dx    = dFdx(uv), dy = dFdy(uv);
    vec2  slide = -view.xy / max(view.z, 0.15) * depth * parallax_aspect();
    float slope = length(slide);
    float z     = 0.0, prev_z = 0.0, prev_gap = 0.0;
    vec2  rg    = parallax_texel(layer, uv, dx, dy);
    for(int i = 0; i < 24; i++)
    {
        float gap = (1.0 - rg.r) - z;
        if(gap <= 0.004)
        {
            /* Past the surface by some of the last step */
            if(gap < 0.0 && prev_gap > 0.0)
                z = mix(prev_z, z, prev_gap / (prev_gap - gap));
            break;
        }
        float cone = rg.g * rg.g * cone_max;
        prev_z   = z;
        prev_gap = gap;
        z  = min(z + max(cone * gap / (slope + cone), (1.0 - z) / float(24 - i)), 1.0);
        rg = parallax_texel(layer, uv + slide * z, dx, dy);
    }
    height = rg.r;
    return slide * z;
}

/* Two height maps blended by height: where the mask is near even, the taller
 * surface shows through */
float height_blend(in float hp, in float hs, in float mask, out float weight)
{
    float a = hp + mask, b = hs + (1.0 - mask);
    float top = max(a, b) - 0.2;
    float wa = max(a - top, 0.0), wb = max(b - top, 0.0);
    weight = wa / max(wa + wb, 1e-4);
    return mix(hs, hp, weight);
}

/* Blended terrain: march both detail heights at once, as an offset in the
 * primary map's uv; ratio is the secondary's scale over the primary's */
vec2 parallax_terrain(
    in vec2 layers, in vec2 uvp, in float ratio, in float mask, in vec3 view, in float depth,
    out float height, out float weight)
{
    vec2  dxp = dFdx(uvp), dyp = dFdy(uvp);
    vec2  slide = -view.xy / max(view.z, 0.15) * depth;
    int   steps = int(mix(24.0, 8.0, clamp(view.z, 0.0, 1.0)));
    float z = 0.0, prev_z = 0.0, prev_gap = 1.0;
    for(int i = 0; i <= 24; i++)
    {
        vec2  o  = slide * z;
        float hp = parallax_texel(layers.x, uvp + o, dxp, dyp).r;
        float hs = parallax_texel(layers.y, (uvp + o) * ratio, dxp * ratio, dyp * ratio).r;
        float w;
        float gap = (1.0 - height_blend(hp, hs, mask, w)) - z;
        if(gap <= 0.0)
        {
            z = mix(prev_z, z, prev_gap / max(prev_gap - gap, 1e-4));
            break;
        }
        if(i >= steps)
            break;
        prev_z   = z;
        prev_gap = gap;
        z += 1.0 / float(steps);
    }
    vec2 o = slide * z;
    height = height_blend(
        parallax_texel(layers.x, uvp + o, dxp, dyp).r,
        parallax_texel(layers.y, (uvp + o) * ratio, dxp * ratio, dyp * ratio).r,
        mask, weight);
    return o;
}

/* The blended height's slope as a normal in the uv frame */
vec3 parallax_terrain_normal(
    in vec2 layers, in vec2 uvp, in float ratio, in float mask, in float depth)
{
    vec2  dxp = dFdx(uvp), dyp = dFdy(uvp);
    float e = 1.0 / 256.0, w;
    float h  = height_blend(parallax_texel(layers.x, uvp, dxp, dyp).r,
                            parallax_texel(layers.y, uvp * ratio, dxp * ratio, dyp * ratio).r, mask, w);
    float hu = height_blend(parallax_texel(layers.x, uvp + vec2(e, 0), dxp, dyp).r,
                            parallax_texel(layers.y, (uvp + vec2(e, 0)) * ratio, dxp * ratio, dyp * ratio).r, mask, w);
    float hv = height_blend(parallax_texel(layers.x, uvp + vec2(0, e), dxp, dyp).r,
                            parallax_texel(layers.y, (uvp + vec2(0, e)) * ratio, dxp * ratio, dyp * ratio).r, mask, w);
    return normalize(vec3(-(hu - h) / e * depth, -(hv - h) / e * depth, 1.0));
}

const uint DETAIL_BIASED_MULTIPLY = 0u;
const uint DETAIL_MULTIPLY        = 1u;
const uint DETAIL_BIASED_ADD      = 2u;

vec3 apply_detail(in vec3 color, in vec3 detail, in uint func)
{
    if(func == DETAIL_MULTIPLY)
        return color * detail;
    if(func == DETAIL_BIASED_ADD)
        return clamp(color + detail * 2.0 - 1.0, 0.0, 1.0);
    return clamp(color * detail * 2.0, 0.0, 1.0);
}

vec4 shader_dummy(in Material mat)
{
    return get_color(base_map_id, mat);
}

/* The lightmap texel under the object as its ambient, and brighter on the
 * side facing the radiosity's incident direction by how directional it is;
 * never darker than the floor it stands on */
bool object_lightmap(out vec3 lit)
{
    lit = vec3(0);
#if USE_MODEL_SHADERS == 1
    InstanceData inst = matrices.data[frag.instanceId];
    if(inst.light_layer < 0)
        return false;
    vec2  uv     = vec2(inst.light_uv & 0xFFFFu, inst.light_uv >> 16) / 65535.0;
    int   layer  = inst.light_layer & 0xFFFF;
    uint  source = uint(inst.light_layer) >> 24;
    vec3  lm     = source == TEX_RGBA8
        ? texture(source_rgba8, vec3(uv, layer), -100.0).bgr
        : texture(source_rgb565, vec3(uv, layer), -100.0).rgb;
    uvec4 packed = (uvec4(inst.light_dir) >> uvec4(0, 8, 16, 24)) & 0xFFu;
    vec3  dir    = vec3(packed.xyz) / 127.5 - 1.0;
    float facing = max(0.0, dot(normalize(frag.normal), normalize(dir)));
    lit = lm * (1.0 + facing * float(packed.w) / 255.0);
    return true;
#else
    return false;
#endif
}

/* An object's light: the lightmap under it, else the skybox's lights for
 * where the camera stands (.w holds them: 1 = exteriors, 2 = interiors) over
 * the matching ambient. Without the flag test a level's sun lights its
 * corridors as brightly as its hillsides. */
/* The sky's outdoor light, whichever space the camera is in */
vec3 sun_direction()
{
    return world.key_lights[0].xyz;
}

/* A cast shadow takes the sun's share out of the baked light: none where
 * it is dim (shade the lightmap already holds, interiors) and none from
 * dynamic lights, added after. Indoors the sun never reaches. */
vec3 cast_shadow(vec3 light, bool interior)
{
#if USE_SHADOWS == 1
    if(interior)
        return light;
    float sunlit = smoothstep(0.15, 0.45, dot(light, vec3(0.299, 0.587, 0.114)));
    if(sunlit <= 0.0)
        return light;
    float hidden = cascade_occlusion(
        frag.position, normalize(frag.normal), normalize(sun_direction()), camera_position);
    return light * (1.0 - hidden * csm_params.y * sunlit);
#else
    return light;
#endif
}

vec3 object_lighting_n(in Material mat, in vec3 normal);

/* An object's strongest light: the lightmap's dominant direction under it,
 * else the first sky light for its space */
bool object_key_light(in Material mat, out vec3 dir, out vec3 color)
{
    dir   = vec3(0, 0, 1);
    color = vec3(0);
#if USE_MODEL_SHADERS == 1
    InstanceData inst = matrices.data[frag.instanceId];
    if(inst.light_layer >= 0)
    {
        vec3 lm;
        object_lightmap(lm);
        uvec4 packed = (uvec4(inst.light_dir) >> uvec4(0, 8, 16, 24)) & 0xFFu;
        dir   = normalize(vec3(packed.xyz) / 127.5 - 1.0);
        color = lm * float(packed.w) / 255.0;
        return packed.w > 0u;
    }
#endif
    bool interior   = (uint(mat.material.flags) & MATERIAL_FLAG_INTERIOR) != 0u;
    uint light_mask = interior ? 2u : 1u;
    for(int li = 0; li < MAX_WORLD_LIGHTS; li++)
    {
        vec4 light_dir = world.lighting[li].light_direction;
        if(dot(light_dir.xyz, light_dir.xyz) < 1e-6 || (uint(light_dir.w) & light_mask) == 0u)
            continue;
        dir   = normalize(light_dir.xyz);
        color = world.lighting[li].light_color.rgb * world.lighting[li].light_color.a;
        return true;
    }
    return false;
}

vec3 object_lighting(in Material mat)
{
    return object_lighting_n(mat, normalize(frag.normal));
}

vec3 object_lighting_n(in Material mat, in vec3 normal)
{
    bool interior   = (uint(mat.material.flags) & MATERIAL_FLAG_INTERIOR) != 0u;
    uint light_mask = interior ? 2u : 1u;
    vec3 lit = interior
        ? world.fog.indoor_ambient.rgb * world.fog.indoor_ambient.a
        : world.fog.outdoor_ambient.rgb * world.fog.outdoor_ambient.a;
    vec3 under;
    if(object_lightmap(under))
    {
        /* The lightmap has no direction: a mapped normal shades it against
         * light from overhead, relative to the surface's own */
        vec3  sky   = normalize(vec3(0.3, 0.2, 1.0));
        vec3  plain = normalize(frag.normal);
        float shade = (0.45 + 0.55 * dot(normal, sky)) / max(0.45 + 0.55 * dot(plain, sky), 0.25);
        lit = under * clamp(shade, 0.45, 1.6);
    } else
        for(int li = 0; li < MAX_WORLD_LIGHTS; li++)
        {
            vec4 light_dir = world.lighting[li].light_direction;
            if(dot(light_dir.xyz, light_dir.xyz) < 1e-6)
                continue;
            if((uint(light_dir.w) & light_mask) == 0u)
                continue;
            lit += world.lighting[li].light_color.rgb
                 * world.lighting[li].light_color.a
                 * max(0.0, dot(normal, normalize(light_dir.xyz)));
        }
    return cast_shadow(clamp(lit, 0.1, 1.0), interior) +
           point_lighting(frag.position, normal);
}

vec4 shader_environment(in Material mat)
{
    const int TYPE_NORMAL           = 0;
    const int TYPE_BLENDED          = 1;
    const int TYPE_BLENDED_SPECULAR = 2;

    const uint micro_map_id     = 1u;
    const uint primary_map_id   = 2u;
    const uint secondary_map_id = 3u;
    const uint bump_map_id      = 4u;

    const uint SENV_FLAG_ALPHA_TESTED = 0x1u;

    uint flags = uint(mat.material.flags & 0x7);
    uint type = uint((mat.material.flags >> 4) & 0x3);

    int has_micro = (mat.material.flags >> 10) & 0x1;
    uint detail_func = uint((mat.material.flags >> 20) & 0x3);
    uint micro_func  = uint((mat.material.flags >> 22) & 0x3);

    bool has_primary   = (uint(mat.maps[primary_map_id].layer) >> 24) != 0u;
    bool has_secondary = (uint(mat.maps[secondary_map_id].layer) >> 24) != 0u;
    bool has_bump      = (uint(mat.maps[bump_map_id].layer) >> 24) != 0u;

    /* A TexturePack normal map of the base, for want of a bump map */
    bool pack_bump     = ((mat.material.flags >> 24) & 0x1) != 0;

    vec2 scroll_uv = mat.material.input4.xy;

    /* Parallax: an offset in base uv where the view ray meets the height
     * map, the height there, and for terrain the blend and slope it gives */
    vec2  parallax   = vec2(0);
    float px_height  = 1.0;
    float px_weight  = -1.0;
    vec3  px_normal  = vec3(0);
    vec3  px_t, px_b, px_n;
#if USE_NORMALMAP == 1
    vec4 px = mat.material.input12;
    /* Cut-outs stay put: the alpha test below does not move with the offset */
    if((render_flags & RENDER_FLAG_PARALLAX) != 0 && px.w > 0.0 && (flags & SENV_FLAG_ALPHA_TESTED) == 0u)
    {
        parallax_frame(px_t, px_b, px_n);
        vec3 view_world = normalize(camera_position - frag.position);
        vec3 view = vec3(dot(view_world, px_t), dot(view_world, px_b), dot(view_world, px_n));
        float scale = mat.maps[bump_map_id].uv_scale.x;
        float sp    = mat.maps[primary_map_id].uv_scale.x;
        float fade_bump = parallax_fade(frag.tex * scale);
        float fade_detail = parallax_fade(frag.tex * sp);
        /* Blended terrain first: its detail heights decide the blend, and
         * a bump map it has still shades it */
        bool terrain = type == uint(TYPE_BLENDED) && px.y >= 0.0 && px.z >= 0.0;
        if(px.x >= 0.0 && has_bump && !terrain && fade_bump > 0.0)
        {
            parallax = parallax_cone(px.x, frag.tex * scale, view, PARALLAX_BUMP_DEPTH * fade_bump, px.w, px_height) / scale;
            /* Crevices the lightmap knows nothing about */
            px_height = mix(1.0, px_height, fade_bump);
        } else if(terrain && fade_detail > 0.0)
        {
            float ratio = mat.maps[secondary_map_id].uv_scale.x / sp;
            float mask  = get_color_with_offset(base_map_id, scroll_uv, mat).a;
            float depth = PARALLAX_DETAIL_DEPTH * fade_detail;
            vec2  o     = parallax_terrain(px.yz, frag.tex * sp, ratio, mask, view, depth, px_height, px_weight);
            px_normal = parallax_terrain_normal(px.yz, frag.tex * sp + o, ratio, mask, depth);
            parallax  = o / sp;
            /* Terrain heights carry each material's own level: no darkening */
            px_height = 1.0;
        }
    }
#endif

    vec4 base = get_color_with_offset(base_map_id, scroll_uv + parallax, mat);
    vec4 micro = has_micro == 1
        ? get_color_with_offset(micro_map_id, parallax * mat.maps[micro_map_id].uv_scale, mat)
        : vec4(1);
    vec4 primary = get_color_with_offset(primary_map_id, parallax * mat.maps[primary_map_id].uv_scale, mat);
    vec4 secondary = get_color_with_offset(secondary_map_id, parallax * mat.maps[secondary_map_id].uv_scale, mat);
    base.rgb *= mix(0.75, 1.0, px_height);

    if((flags & SENV_FLAG_ALPHA_TESTED) != 0u && has_bump && !pack_bump)
    {
        vec4 bump_texel = get_color(bump_map_id, mat);
        if(bump_texel.a < 0.05)
            discard;
    }

    if((render_flags & RENDER_FLAG_ONLY_DIFFUSE) != 0)
        return vec4(base.rgb, 1);
    if((render_flags & RENDER_FLAG_ONLY_MULTIPURPOSE) != 0)
        return vec4(primary.rgb, 1);
    if((render_flags & RENDER_FLAG_ONLY_MULTIPURPOSE2) != 0)
        return vec4(secondary.rgb, 1);
    if((render_flags & RENDER_FLAG_ONLY_MICRO) != 0)
        return vec4(micro.rgb, 1);
    if((render_flags & RENDER_FLAG_ONLY_AUX) != 0)
        return vec4(base.a, secondary.a, micro.a, 1);
#if USE_LIGHTMAPS == 1
    vec4 lightmap = (render_flags & RENDER_FLAG_LIGHTMAP) != 0
        ? get_light(mat, frag.light_tex)
        : vec4(1.0);
    if((render_flags & RENDER_FLAG_ONLY_LIGHTMAP) != 0)
        return lightmap;
#endif

    float factor = px_weight >= 0.0 ? px_weight : (type == TYPE_NORMAL ? secondary.a : base.a);
    vec4 blend = vec4(1);
    if(has_primary && has_secondary)
        blend = (primary * factor) + (secondary * (1.0 - factor));
    else if(has_primary)
        blend = primary;
    else if(has_secondary)
        blend = secondary;
    float specular = (type == TYPE_BLENDED && has_micro == 1)
        ? micro.a : base.a;

#if USE_NORMALMAP == 1
    /* The alpha test above still reads the bump map's alpha */
    vec4 normal = has_bump && !pack_bump && (render_flags & RENDER_FLAG_NO_BUMP) == 0
        ? get_bump(bump_map_id, parallax * mat.maps[bump_map_id].uv_scale, mat)
        : vec4(0, 0, 1, dot(vec3(0, 0, 1), light_direction()));
    if(pack_bump && (render_flags & RENDER_FLAG_NO_BUMP) == 0)
    {
        vec3 ts = normalize(transpose(tbn_matrix()) * pack_normal(bump_map_id, parallax, mat));
        normal  = vec4(ts, dot(ts, light_direction()));
    }
    if(px_weight >= 0.0)
    {
        /* Terrain slope from its heights, into the vertex tangent frame; a
         * bump map's detail adds on top */
        vec3 world = px_t * px_normal.x + px_b * px_normal.y + px_n * px_normal.z;
        vec3 ts    = normalize(transpose(tbn_matrix()) * world);
        if(has_bump)
            ts = normalize(vec3(ts.xy + normal.xy, ts.z * normal.z));
        normal = vec4(ts, dot(ts, light_direction()));
    }
#endif

#if USE_REFLECTIONS == 1
    int reflective = (mat.material.flags >> 6) & 0x1;
    vec3 reflection   = vec3(1.0);
    vec3 refl_color   = vec3(1.0);
    float refl_strength = 0.0;
    if(reflective > 0 && (render_flags & RENDER_FLAG_REFLECTION) != 0)
    {
        uint reflect_type = uint((mat.material.flags >> 7) & 0x3);
        float lightmap_brightness = mat.material.input1.x;

        vec3 view_world  = normalize(camera_position - frag.position);
        vec3 surf_normal = normalize(frag.normal);
#if USE_NORMALMAP == 1
        vec3 world_bump  = normalize(tbn_matrix() * normal.rgb);
#else
        vec3 world_bump  = surf_normal;
#endif

        // bumped_cube=0: perturbed normal; flat_cube=1: geometric normal; bumped_radiosity=2: bumped
        vec3 refl_normal = (reflect_type == 1u) ? surf_normal : world_bump;
        float NdotV      = clamp(dot(refl_normal, view_world), 0.0, 1.0);
        vec3 reflect_dir = reflect(-view_world, refl_normal);
        reflection       = get_cube_color(reflect_dir, mat).rgb;
        vec4 screen = screen_reflection(frag.position, reflect_dir, 0.0);
        reflection  = with_screen_reflection(reflection, screen);
        /* A live mirror reflects the world drawn for it, rippled by the bump */
        if(SCREEN_SAMPLERS && ((mat.material.flags >> 11) & 0x1) != 0 && mirror_screen.z > 0.5)
        {
            vec2 uv    = gl_FragCoord.xy * mirror_screen.xy + (world_bump.xy - surf_normal.xy) * 0.05;
            reflection = texture(mirror_map, uv).rgb;
        }

        vec4 perp_color     = mat.material.input2;
        vec4 parallel_color = mat.material.input3;
        float t   = 1.0 - NdotV; // perp=grazing(NdotV=0), parallel=straight-on(NdotV=1)
        refl_color    = mix(parallel_color.rgb, perp_color.rgb, t);
        refl_strength = mix(parallel_color.a,   perp_color.a,   t);

#if USE_LIGHTMAPS == 1
        float lm_luma   = dot(lightmap.rgb, vec3(0.299, 0.587, 0.114));
        refl_strength  *= mix(0.5 + 0.5 * lm_luma, 1.0, lightmap_brightness);
#endif
    }
#endif
#if USE_NORMALMAP == 1
    float light_z     = light_direction().z;
    float bump_factor = clamp(
        1.0 + (normal.a - light_z) / max(light_z + 1.0, 0.5), 0.1, 2.0);
    if((render_flags & RENDER_FLAG_ONLY_NORMALS) != 0)
        return vec4(normalize(frag.normal), 1);
    if((render_flags & RENDER_FLAG_ONLY_NORMALMAP) != 0)
        return vec4(normal.rgb, 1);
#endif
    vec3 out_color = base.rgb;
    if(has_primary || has_secondary)
        out_color = apply_detail(out_color, blend.rgb, detail_func);
    if(has_micro == 1)
        out_color = apply_detail(out_color, micro.rgb, micro_func);
#if USE_LIGHTMAPS == 1
    out_color *= cast_shadow(
                     lightmap.rgb,
                     (uint(mat.material.flags) & MATERIAL_FLAG_INTERIOR) != 0u) +
                 point_lighting(frag.position, normalize(frag.normal));
#else
    out_color *= object_lighting(mat);
#endif
#if USE_REFLECTIONS == 1
    vec3 refl_out = reflection * refl_color * refl_strength * specular;
    if((render_flags & RENDER_FLAG_ONLY_REFLECTIONS) != 0)
        return vec4(refl_out, 1);
#endif
#if USE_NORMALMAP == 1
    /* Bump shading is diffuse lighting; it does not scale the reflection */
    out_color *= bump_factor;
#endif
#if USE_REFLECTIONS == 1
    out_color = clamp(out_color + refl_out, 0.0, 1.0);
#endif

#if USE_SELF_ILLUMINATION == 1
    if(mat.lightmap.meta1 != 0)
    {
        vec4 self_illum_tex  = get_color(micro_map_id, mat);
        vec3 primary_color   = mat.material.input5.rgb;
        vec3 secondary_color = mat.material.input6.rgb;
        vec3 plasma_on_color = mat.material.input7.rgb;
        float plasma_anim    = mat.material.input7.a;
        // B = plasma mask, A = animation reference phase
        float plasma_prox    = self_illum_tex.b
            * max(0.0, 1.0 - abs(plasma_anim - self_illum_tex.a));
        out_color += self_illum_tex.r * primary_color
                   + self_illum_tex.g * secondary_color
                   + plasma_prox * plasma_on_color;
    }
#endif

    return vec4(out_color, 1.0);
}

#if USE_CHICAGO == 1

const uint F_CURRENT                     = 0u;
const uint F_NEXT                        = 1u;
const uint F_MUL                         = 2u;
const uint F_DOUBLE_MUL                  = 3u;
const uint F_ADD                         = 4u;
const uint F_ADD_SIGNED_CURRENT          = 5u;
const uint F_ADD_SIGNED_NEXT             = 6u;
const uint F_SUB_SIGNED_CURRENT          = 7u;
const uint F_SUB_SIGNED_NEXT             = 8u;
const uint F_BLEND_CURRENT_ALPHA         = 9u;
const uint F_BLEND_CURRENT_ALPHA_INVERSE = 10u;
const uint F_BLEND_NEXT_ALPHA            = 11u;
const uint F_BLEND_NEXT_ALPHA_INVERSE    = 12u;

void chicago_stage(out vec4 dst, in vec4 i1, in vec4 last, in vec4 i2, in uint flags)
{
    uint cf = flags & 0xFu;
    uint af = (flags >> 4) & 0xFu;

    if(cf == F_CURRENT)
        dst.rgb = i1.rgb;
    else if(cf == F_NEXT)
        dst.rgb = i2.rgb;
    else if(cf == F_MUL)
        dst.rgb = i1.rgb * i2.rgb;
    else if(cf == F_DOUBLE_MUL)
        dst.rgb = i1.rgb * i2.rgb * 2;
    else if(cf == F_ADD || cf == F_ADD_SIGNED_CURRENT || cf == F_ADD_SIGNED_NEXT)
        dst.rgb = i1.rgb + i2.rgb;
    else if(cf == F_SUB_SIGNED_CURRENT || cf == F_SUB_SIGNED_NEXT)
        dst.rgb = i1.rgb - i2.rgb;
    else if(cf == F_BLEND_CURRENT_ALPHA)
        dst.rgb = i1.rgb + i2.rgb * last.a;
    else if(cf == F_BLEND_CURRENT_ALPHA_INVERSE)
        dst.rgb = i1.rgb + i2.rgb * (1 - last.a);
    else if(cf == F_BLEND_NEXT_ALPHA)
        dst.rgb = i1.rgb + i2.rgb * i2.a;
    else if(cf == F_BLEND_NEXT_ALPHA_INVERSE)
        dst.rgb = i1.rgb + i2.rgb * (1 - i2.a);

    if(af == F_CURRENT)
        dst.a = i1.a;
    else if(af == F_NEXT)
        dst.a = i1.a;
    else if(af == F_MUL)
        dst.a = i1.a * i2.a;
    else if(af == F_DOUBLE_MUL)
        dst.a = i1.a * i2.a * 2;
    else if(af == F_ADD || af == F_ADD_SIGNED_CURRENT || af == F_ADD_SIGNED_NEXT)
        dst.a = i1.a + i2.a;
    else if(af == F_SUB_SIGNED_CURRENT || af == F_SUB_SIGNED_NEXT)
        dst.a = i1.a - i2.a;
    else if(af == F_BLEND_CURRENT_ALPHA)
        dst.a = i1.a * last.a;
    else if(af == F_BLEND_CURRENT_ALPHA_INVERSE)
        dst.a = i1.a * (1 - last.a);
    else if(af == F_BLEND_NEXT_ALPHA)
        dst.a = i1.a + i2.a * last.a;
    else if(af == F_BLEND_NEXT_ALPHA_INVERSE)
        dst.a = i1.a + i2.a * (1 - i2.a);
}

vec4 chicago_blend(vec4 c1, vec4 c2, vec4 c3, vec4 c4, uint flags, in Material mat)
{
    vec4 out_color = c1;
    if((uint(mat.maps[1].layer) >> 24) != 0u)
        chicago_stage(out_color, c1, c1, c2, flags & 0xFFu);
    if((uint(mat.maps[2].layer) >> 24) != 0u)
        chicago_stage(out_color, out_color, c2, c3, (flags >> 8) & 0xFFu);
    if((uint(mat.maps[3].layer) >> 24) != 0u)
        chicago_stage(out_color, out_color, c3, c4, (flags >> 16) & 0xFFu);
    return out_color;
}

/* first_map_type: 1 reflects the view about the surface, 2-3 look along it */
vec4 chicago_first_map(in vec2 offset, in Material mat)
{
    uint type = uint(mat.lightmap.meta2) >> 8;
    if(type == 0u)
        return get_color_with_offset(0u, offset, mat);
    vec3 view_world = normalize(camera_position - frag.position);
    vec3 dir = type == 1u ? reflect(-view_world, normalize(frag.normal)) : -view_world;
    return get_cube_color(dir, mat);
}

vec4 chicago_framebuffer_alpha(vec4 color, in Material mat)
{
    uint bm = uint(mat.lightmap.meta2) & 0xFFu;
    if(bm == 3u || bm == 5u || bm == 6u)
        color.a = 1.0;
    return color;
}

vec4 chicago_map(in uint map_id, in vec2 offset, in Material mat)
{
    return (uint(mat.maps[map_id].layer) >> 24) != 0u ? get_color_with_offset(map_id, offset, mat) : vec4(1.0);
}

vec4 shader_chicago(in Material mat)
{
    /* schi supports up to 4 maps just like scex — the Xbox sky dome chains
     * star detail + a blue gradient in maps 2+, which chicago_blend gates on
     * their layer being assigned. */
    vec2 o1 = mat.material.input1.xy;
    vec2 o2 = mat.material.input2.xy;
    vec2 o3 = mat.material.input2.zw;
    vec2 o4 = mat.material.input3.xy;

    vec4 c1 = chicago_first_map(o1, mat);
    vec4 c2 = chicago_map(1u, o2, mat);
    vec4 c3 = chicago_map(2u, o3, mat);
    vec4 c4 = chicago_map(3u, o4, mat);

    uint flags = uint(mat.lightmap.meta1);
    return chicago_framebuffer_alpha(
        chicago_blend(c1, c2, c3, c4, flags, mat), mat);
}

#else

vec4 shader_chicago(in Material mat)
{
    return vec4(shader_dummy(mat).rgb, 1.0);
}

#endif

/* Input mapping (shader_transparent::mapping_t) — NV register-combiner
 * input mappings. u = max(0,x) is the "unsigned" clamp the hardware applies. */
vec2 sotr_mapping(uint m)
{
    float scale = (m == 2u || m == 3u ? 2.0 : 1.0) * ((m & 1u) != 0u ? -1.0 : 1.0);
    float bias  = m == 1u || m == 3u ? 1.0 : m == 2u ? -1.0 : m == 4u ? -0.5 : m == 5u ? 0.5 : 0.0;
    return vec2(scale, bias);
}
vec3 sotr_cmap(vec3 v, uint m)
{
    vec2 sb = sotr_mapping(m);
    return (m >= 6u ? v : clamp(v, 0.0, m == 1u ? 1.0 : 1e9)) * sb.x + sb.y;
}
float sotr_smap(float v, uint m)
{
    vec2 sb = sotr_mapping(m);
    return (m >= 6u ? v : clamp(v, 0.0, m == 1u ? 1.0 : 1e9)) * sb.x + sb.y;
}

/* Apply output mapping (output_mapping_t) */
vec3 sotr_omap(vec3 v, uint m)
{
    if(m == 1u) return v * 0.5;
    if(m == 2u) return v * 2.0;
    if(m == 3u) return v * 4.0;
    if(m == 4u) return v - 0.5;
    if(m == 5u) return v * 2.0 - 1.0;
    return v;
}
float sotr_somap(float v, uint m)
{
    if(m == 1u) return v * 0.5;
    if(m == 2u) return v * 2.0;
    if(m == 3u) return v * 4.0;
    if(m == 4u) return v - 0.5;
    if(m == 5u) return v * 2.0 - 1.0;
    return v;
}

/* Combiner register file (color_output destinations / inputs):
 * r1=scratch_color_0 (final), r2=scratch_color_1,
 * r3=vertex_color_0, r4=vertex_color_1, r5..r8=map_color_0..3.
 * Stages may WRITE any of these (incl. vertex/map registers) and later
 * stages read them back. Register 0 is the discard sink.
 * Vertex registers initialize to 1 — the engine substitutes fade factors
 * there and "no fade" is 1, not 0 (0 nukes any multiply stage to black). */

/* Separate globals rather than an array: a dynamically indexed array gets
 * private memory on Adreno, which halved the frame rate wherever sotr drew.
 * Globals also avoid GLSL's by-value array copies into the input lookups. */
vec4 sotr_r1, sotr_r2, sotr_r3, sotr_r4, sotr_r5, sotr_r6, sotr_r7, sotr_r8;

void sotr_set_rgb(uint i, vec3 v)
{
    if(i == 0u)
        return;
    if(i == 1u) sotr_r1.rgb = v;
    else if(i == 2u) sotr_r2.rgb = v;
    else if(i == 3u) sotr_r3.rgb = v;
    else if(i == 4u) sotr_r4.rgb = v;
    else if(i == 5u) sotr_r5.rgb = v;
    else if(i == 6u) sotr_r6.rgb = v;
    else if(i == 7u) sotr_r7.rgb = v;
    else if(i == 8u) sotr_r8.rgb = v;
}

void sotr_set_a(uint i, float v)
{
    if(i == 0u)
        return;
    if(i == 1u) sotr_r1.a = v;
    else if(i == 2u) sotr_r2.a = v;
    else if(i == 3u) sotr_r3.a = v;
    else if(i == 4u) sotr_r4.a = v;
    else if(i == 5u) sotr_r5.a = v;
    else if(i == 6u) sotr_r6.a = v;
    else if(i == 7u) sotr_r7.a = v;
    else if(i == 8u) sotr_r8.a = v;
}

/* What an input (blam::shader::color_input) reads. Both enums name the same
 * registers; from 15 on, one channel of the registers 5 and up again. r3/r4 are
 * the vertex registers: vertex_color_0 is the diffuse light, vertex_color_1
 * the perpendicular fade. */
vec4 sotr_in(uint i, vec4 c0, vec4 c1)
{
    uint r = i >= 15u ? i - 10u : i;
    if(r <  5u) return vec4(r == 1u ? 1.0 : r == 2u ? 0.5 : r == 3u ? -1.0 : r == 4u ? -0.5 : 0.0);
    if(r == 5u) return sotr_r5; // map 0..3
    if(r == 6u) return sotr_r6;
    if(r == 7u) return sotr_r7;
    if(r == 8u) return sotr_r8;
    if(r == 9u) return sotr_r3; // vertex 0/1
    if(r == 10u) return sotr_r4;
    if(r == 11u) return sotr_r1; // scratch 0/1
    if(r == 12u) return sotr_r2;
    return r == 13u ? c0 : r == 14u ? c1 : vec4(0.0);
}

/* 15 on: the colour's alpha, the alpha's blue */
vec3 sotr_cin(uint i, vec4 c0, vec4 c1)
{
    vec4 v = sotr_in(i, c0, c1);
    return i >= 15u ? v.aaa : v.rgb;
}

float sotr_ain(uint i, vec4 c0, vec4 c1)
{
    vec4 v = sotr_in(i, c0, c1);
    return i >= 15u ? v.b : v.a;
}

/* Read the stage data straight out of the UBO. Copying it into a local first
 * puts the dynamically indexed stage array in private memory, which the
 * compiler can only back with scratch: on Intel that doubled this shader's
 * instruction count and its spills. */
#define TR_DATA  tr.instance[frag.instanceId]
#define TR_STAGE tr.instance[frag.instanceId].stages[si]

vec4 shader_transparent(in Material mat)
{
    /* Register file: 0=discard sink, 1/2=scratch, 3/4=vertex (init 1 =
     * "no fade"), 5..8=map colors. All writable, per NV combiner rules. */
    /* Per-map UV scroll offsets, animated CPU-side (input2 = maps 0/1,
     * input3 = maps 2/3) */
    vec4 uv01 = mat.material.input2;
    vec4 uv23 = mat.material.input3;

    sotr_r1 = vec4(0);
    sotr_r2 = vec4(0);
    sotr_r3 = vec4(1);
    sotr_r4 = vec4(1);
    sotr_r5 = get_color_with_offset(0u, uv01.xy, mat);
    sotr_r6 = get_color_with_offset(1u, uv01.zw, mat);
    sotr_r7 = get_color_with_offset(2u, uv23.xy, mat);
    sotr_r8 = get_color_with_offset(3u, uv23.zw, mat);

    int num_stages = int(TR_DATA.num_stages);
    if(num_stages == 0)
        return sotr_r5;

    for(int si = 0; si < num_stages && si < 7; si++)
    {
        uint cin  = TR_STAGE.color_in;
        uint ain  = TR_STAGE.alpha_in;
        uint outs = TR_STAGE.outputs;

        /* Decode color inputs */
        uint ca_i = cin & 0x1Fu,        ca_m = (cin >> 5)  & 7u;
        uint cb_i = (cin >> 8)  & 0x1Fu, cb_m = (cin >> 13) & 7u;
        uint cc_i = (cin >> 16) & 0x1Fu, cc_m = (cin >> 21) & 7u;
        uint cd_i = (cin >> 24) & 0x1Fu, cd_m = (cin >> 29) & 7u;

        /* Decode alpha inputs */
        uint aa_i = ain & 0x1Fu,        aa_m = (ain >> 5)  & 7u;
        uint ab_i = (ain >> 8)  & 0x1Fu, ab_m = (ain >> 13) & 7u;
        uint ac_i = (ain >> 16) & 0x1Fu, ac_m = (ain >> 21) & 7u;
        uint ad_i = (ain >> 24) & 0x1Fu, ad_m = (ain >> 29) & 7u;

        /* Decode outputs: color occupies bits [0..16] (17 bits — the output
         * map's top bit is bit 16), alpha starts at bit 17. */
        uint c_ab_d  = outs & 0xFu,        c_ab_fn = (outs >> 4) & 1u;
        uint c_cd_d  = (outs >> 5) & 0xFu,  c_cd_fn = (outs >> 9) & 1u;
        uint c_sum_d = (outs >> 10) & 0xFu, c_om   = (outs >> 14) & 7u;
        uint a_ab_d  = (outs >> 17) & 0xFu;
        uint a_cd_d  = (outs >> 21) & 0xFu;
        uint a_sum_d = (outs >> 25) & 0xFu, a_om   = (outs >> 29) & 7u;

        /* Inputs are read from the register state at stage entry and every
         * output lands after the last read below, so the file is read in
         * place: a stage-entry copy would only duplicate it. */
        /* constant_color0 ramps between its bounds, alpha included, and the
         * CPU hands us the time-animated value. With a_out_controls_color0_anim
         * the ramp is driven by this stage's alpha output instead, so the alpha
         * chain is resolved first and the colour inputs read the result. These
         * shaders use the constant to blend their static map against scrolling
         * noise; pinned at one end the static map never shows and the effect
         * smears. constant_color1 is a plain constant. */
        vec4 c0 = TR_STAGE.color0;
        vec4 c1 = TR_STAGE.color1;

        bool alpha_mux = (TR_STAGE.flags & 2u) != 0u;
        if((TR_STAGE.flags & 4u) != 0u)
            c0 = mix(TR_STAGE.color0, TR_STAGE.color0_up,
                     clamp(sotr_r1.a, 0.0, 1.0));
        /* Pairs of zeroes, as most second ones are, are skipped */
        float a_ab = 0.0;
        float a_cd = 0.0;
        if((ain & 0xFFFFu) != 0u)
            a_ab = sotr_smap(sotr_ain(aa_i, c0, c1), aa_m) * sotr_smap(sotr_ain(ab_i, c0, c1), ab_m);
        if((ain >> 16) != 0u)
            a_cd = sotr_smap(sotr_ain(ac_i, c0, c1), ac_m) * sotr_smap(sotr_ain(ad_i, c0, c1), ad_m);
        float a_sum =
            alpha_mux ? (sotr_r1.a >= 0.5 ? a_cd : a_ab) : (a_ab + a_cd);

        /* Color: get + map inputs */
        vec3 c_ab = vec3(0.0);
        vec3 c_cd = vec3(0.0);
        if((cin & 0xFFFFu) != 0u)
        {
            vec3 ca = sotr_cmap(sotr_cin(ca_i, c0, c1), ca_m);
            vec3 cb = sotr_cmap(sotr_cin(cb_i, c0, c1), cb_m);
            c_ab    = c_ab_fn == 0u ? ca * cb : vec3(dot(ca, cb));
        }
        if((cin >> 16) != 0u)
        {
            vec3 cc = sotr_cmap(sotr_cin(cc_i, c0, c1), cc_m);
            vec3 cd = sotr_cmap(sotr_cin(cd_i, c0, c1), cd_m);
            c_cd    = c_cd_fn == 0u ? cc * cd : vec3(dot(cc, cd));
        }

        /* mux_sum destination: sum by default; with the color_mux/alpha_mux
         * stage flag it's the combiner MUX, selecting CD when r0.a ≥ 0.5,
         * else AB. Summing where mux was meant over-brightens badly. */
        bool color_mux = (TR_STAGE.flags & 1u) != 0u;
        vec3 c_sum =
            color_mux ? (sotr_r1.a >= 0.5 ? c_cd : c_ab) : (c_ab + c_cd);

        /* Route color outputs; registers clamp to [-1, 1] on write. */
        sotr_set_rgb(c_ab_d, clamp(sotr_omap(c_ab, c_om), -1.0, 1.0));
        sotr_set_rgb(c_cd_d, clamp(sotr_omap(c_cd, c_om), -1.0, 1.0));
        sotr_set_rgb(c_sum_d, clamp(sotr_omap(c_sum, c_om), -1.0, 1.0));

        sotr_set_a(a_ab_d, clamp(sotr_somap(a_ab, a_om), -1.0, 1.0));
        sotr_set_a(a_cd_d, clamp(sotr_somap(a_cd, a_om), -1.0, 1.0));
        sotr_set_a(a_sum_d, clamp(sotr_somap(a_sum, a_om), -1.0, 1.0));
    }

    vec4 sc0 = sotr_r1;

    /* blend_mode (chicago::framebuffer_blending):
     * 0=alpha_blend 1=multiply 2=double_multiply 3=add 4=subtract
     * 5=component_min 6=component_max 7=alpha_multiply_add
     * The engine's additive state is (SRC_ALPHA, ONE), but that is what
     * `alpha_multiply_add` asks for. Plain `add`, like component_min/max, is
     * alpha-independent — modulating it by the combiner alpha erases every
     * shader whose alpha chain resolves low. */
    uint bm = TR_DATA.blend_mode;
    if(bm == 3u || bm == 5u || bm == 6u)
        sc0.a = 1.0;
    return sc0;
}

#undef TR_DATA
#undef TR_STAGE

const uint SOSO_FLAG_DETAIL_AFTER_REFLECTION      =   0x1;
const uint SOSO_FLAG_DETAIL_FUNC_MUL              =   0x2;
const uint SOSO_FLAG_DETAIL_FUNC_DOUBLE_BIAS_ADD  =   0x4;
const uint SOSO_FLAG_DETAIL_MASK_REFLECTION       =   0x8;
const uint SOSO_FLAG_DETAIL_MASK_REFLECTION_INV   =  0x10;
const uint SOSO_FLAG_DETAIL_MASK_CHANGE_COLOR     =  0x20;
const uint SOSO_FLAG_DETAIL_MASK_CHANGE_COLOR_INV =  0x40;
const uint SOSO_FLAG_DETAIL_MASK_SELF_ILLUM       =  0x80;
const uint SOSO_FLAG_DETAIL_MASK_SELF_ILLUM_INV   = 0x100;
const uint SOSO_FLAG_DETAIL_MASK_MULTI_ALPHA      = 0x200;
const uint SOSO_FLAG_DETAIL_MASK_MULTI_ALPHA_INV  = 0x400;
const uint SOSO_FLAG_NO_ALPHA_TEST                = 0x800;

vec4 shader_model(in Material mat)
{
    const uint multi_map_id  = 1u;
    const uint detail_map_id = 2u;
    const uint normal_map_id = 3u;
    const uint mask_map_id   = 4u;

    const int flags = mat.material.flags;

    float alpha_ref = 0.5;
    vec4 color = get_color(base_map_id, mat);
    if((uint(flags) & SOSO_FLAG_NO_ALPHA_TEST) == 0u && color.a < alpha_ref)
        discard;

    bool detail_mask_reflection = (flags & SOSO_FLAG_DETAIL_MASK_REFLECTION) != 0;
    bool detail_mask_reflection_inv = (flags & SOSO_FLAG_DETAIL_MASK_REFLECTION_INV) != 0;
    bool detail_mask_change_color = (flags & SOSO_FLAG_DETAIL_MASK_CHANGE_COLOR) != 0;
    bool detail_mask_change_color_inv = (flags & SOSO_FLAG_DETAIL_MASK_CHANGE_COLOR_INV) != 0;
    bool detail_mask_self_illum = (flags & SOSO_FLAG_DETAIL_MASK_SELF_ILLUM) != 0;
    bool detail_mask_self_illum_inv = (flags & SOSO_FLAG_DETAIL_MASK_SELF_ILLUM_INV) != 0;
    bool detail_mask_multi_alpha = (flags & SOSO_FLAG_DETAIL_MASK_MULTI_ALPHA) != 0;
    bool detail_mask_multi_alpha_inv = (flags & SOSO_FLAG_DETAIL_MASK_MULTI_ALPHA_INV) != 0;

    /* The material's change colour, its alpha naming the source A..D (1..4)
     * so an object with its own colour there shows that one instead */
    vec4 primary_change_color = mat.material.input2;
    {
        int src = int(primary_change_color.a + 0.5) - 1;
        primary_change_color.a = primary_change_color.a > 0.5 ? 1.0 : 0.0;
#if USE_MODEL_SHADERS == 1
        if(src >= 0 && src < 4)
        {
            uint own = matrices.data[frag.instanceId].change_colors[src];
            if((own >> 24) != 0u)
                primary_change_color.rgb = vec3(
                    float(own & 0xffu), float((own >> 8) & 0xffu), float((own >> 16) & 0xffu)) / 255.0;
        }
#endif
    }

    vec4 detail = get_color(detail_map_id, mat);
    bool has_detail = (mat.maps[detail_map_id].layer >> 24) != 0;

    /* TexturePack normal map for the base, in the screen-derivative frame so
     * mirrored and shared UVs need no tangents */
    vec3 surface_normal = normalize(frag.normal);
#if USE_NORMALMAP == 1
    if((render_flags & RENDER_FLAG_MODEL_NORMALS) != 0 && (render_flags & RENDER_FLAG_NO_BUMP) == 0 &&
       mat.material.input12.x > 0.0)
    {
        surface_normal = pack_normal(normal_map_id, vec2(0), mat);
    }
#endif
    vec4 multi = get_color(multi_map_id, mat);
    int multi_source = mat.maps[multi_map_id].layer >> 24;
    if(multi_source == 0)
        multi = vec4(0);
    float detail_factor = 1.0;
#ifdef MULTIPURPOSE_XBOX
    float specular_factor = multi.r;
    float illum_factor = multi.g;
    float color_change = multi.b;
#else
    // TODO: Figure out which one is really specular
    // Guerilla only lies, it says R is specular
    // but some important models don't get shiny that way
    // Some models have correct specular in R/B, others in A
    // Master Chief has A as specular
    // Old-style marines have specular in R or B
    float specular_factor = multi.b;
    float illum_factor = multi.g;
    float color_change = multi.a;
#endif

    if((render_flags & RENDER_FLAG_ONLY_DIFFUSE) != 0)
        return vec4(color.rgb, 1);
    if((render_flags & RENDER_FLAG_ONLY_DETAIL) != 0)
        return vec4(detail.rgb, 1);
    if((render_flags & RENDER_FLAG_ONLY_MULTIPURPOSE) != 0)
        return vec4(multi.rgb, 1);
    if((render_flags & RENDER_FLAG_ONLY_MULTIPURPOSE2) != 0)
        return vec4(multi.a, color.a, detail.a, 1);
    if((render_flags & RENDER_FLAG_ONLY_NORMALS) != 0)
        return vec4(surface_normal * 0.5 + 0.5, 1);

    // TODO: Include animation on illum_factor

#if USE_REFLECTIONS == 1
    vec3 view_world = normalize(camera_position - frag.position);
    vec3  reflection  = vec3(0);
    float refl_amount = 0.0;
    if((render_flags & RENDER_FLAG_REFLECTION) != 0)
    {
        float NdotV_m      = clamp(dot(surface_normal, view_world), 0.0, 1.0);
        float fresnel_m    = 1.0 - NdotV_m;
        vec3 reflect_dir   = reflect(-view_world, surface_normal);
        vec4 perp_m        = mat.material.input3;
        vec4 para_m        = mat.material.input4;
        /* Perpendicular at grazing, parallel head-on, as shader_environment
         * reads them. */
        float refl_strength = mix(para_m.a,   perp_m.a,   fresnel_m);
        vec3  refl_color    = mix(para_m.rgb, perp_m.rgb, fresnel_m);
        /* The cube map, tinted per shader. How much of it replaces the
         * surface is the shader's own reflection brightness times the
         * multipurpose map's shiny channel, so a dull ammo bag (brightness
         * 0.5) and a lacquered storage crate (1.0) stay apart, and a model's
         * unpolished parts keep their diffuse. */
        reflection  = get_cube_color(reflect_dir, mat).rgb;
        /* Clear of itself first: a moving model is in the last frame too */
        vec4 screen_m = screen_reflection(frag.position, reflect_dir, 0.3);
        reflection    = with_screen_reflection(reflection, screen_m);
        reflection *= refl_color;
        refl_amount = clamp(refl_strength * specular_factor, 0.0, 1.0);
        if((render_flags & RENDER_FLAG_ONLY_REFLECTIONS) != 0)
            return vec4(reflection * refl_amount, 1);
    }
    if((render_flags & RENDER_FLAG_ONLY_REFLECTIONS) != 0)
        return vec4(0.0, 0.0, 0.0, 1.0); /* non-reflective surfaces -> black */
#else
    vec3  reflection  = vec3(0);
    float refl_amount = 0.0;
#endif

    vec3 lit = object_lighting_n(mat, surface_normal);

    if(detail_mask_reflection)
        detail_factor = specular_factor;
    else if(detail_mask_reflection_inv)
        detail_factor = 1 - specular_factor;
    else if(detail_mask_change_color)
        detail_factor = color_change;
    else if(detail_mask_change_color_inv)
        detail_factor = 1 - color_change;
    else if(detail_mask_self_illum)
        detail_factor = illum_factor;
    else if(detail_mask_self_illum_inv)
        detail_factor = 1 - illum_factor;
    else if(detail_mask_multi_alpha)
        detail_factor = multi.a;
    else if(detail_mask_multi_alpha_inv)
        detail_factor = 1 - multi.a;

    if(!has_detail)
        detail_factor = 0.0;

    color.rgb = color.rgb * mix(
        vec3(1), primary_change_color.rgb,
        color_change * primary_change_color.a);
    vec3 albedo = color.rgb;
    color.rgb   = clamp(lit * color.rgb + albedo * illum_factor, 0.0, 1.0);

    /* The detail map combines by the shader's own function, the default being
     * the same 2x modulate the environment shader uses; plain multiplication
     * halves the model. detail_factor stays the mask that says how much of the
     * detail applies. */
    uint soso_detail_func =
        (uint(flags) & SOSO_FLAG_DETAIL_FUNC_MUL) != 0u
            ? DETAIL_MULTIPLY
            : ((uint(flags) & SOSO_FLAG_DETAIL_FUNC_DOUBLE_BIAS_ADD) != 0u
                   ? DETAIL_BIASED_ADD
                   : DETAIL_BIASED_MULTIPLY);

    /* The reflection blends toward the cube, so the detail map has to land on
     * top of it or a shiny surface loses its panelling entirely — the hull of
     * a dropship is reflective across its whole multipurpose mask. On a matte
     * surface the reflection is zero and the order makes no difference. */
    color.rgb = mix(color.rgb, reflection, refl_amount * 0.8);
    color.rgb = clamp(
        mix(color.rgb, apply_detail(color.rgb, detail.rgb, soso_detail_func),
            detail_factor), 0.0, 1.0);

    /* TexturePack skin: light wrapping past the terminator, tinted, and a
     * wet highlight; the mask keeps it off armour and gear */
    vec4 scatter = mat.material.input5;
    vec4 sheen   = mat.material.input6;
    vec3 key_dir, key_color;
    if((render_flags & RENDER_FLAG_SKIN) != 0 && (scatter.a > 0.0 || sheen.x > 0.0) &&
       object_key_light(mat, key_dir, key_color))
    {
        /* Flesh, and how much of it is thin enough to let light through */
        vec2 flesh = mat.material.input12.y > 0.0 ? get_color(mask_map_id, mat).ra : vec2(1.0, 0.0);
        /* The lightmap's direction is often faint; its colour carries the room */
        key_color += 0.5 * lit;
        float ndl  = dot(surface_normal, key_dir);
        float wrap = sheen.z;
        float bleed = max((ndl + wrap) / (1.0 + wrap), 0.0) - max(ndl, 0.0);
        vec3  to_eye  = normalize(camera_position - frag.position);
        /* Light from behind coming out through the thin parts */
        float through = flesh.y * pow(max(dot(to_eye, -normalize(key_dir + surface_normal * 0.3)), 0.0), 3.0);
        color.rgb += albedo * scatter.rgb * scatter.a * (bleed * (1.0 + flesh.y) + through) * key_color * flesh.x;

        float spec   = pow(max(dot(surface_normal, normalize(key_dir + to_eye)), 0.0), max(sheen.y, 1.0));
        float rim    = pow(1.0 - max(dot(surface_normal, to_eye), 0.0), 4.0);
        color.rgb += (spec * key_color + rim * 0.8 * lit) * sheen.x * flesh.x;
        color.rgb = clamp(color.rgb, 0.0, 1.0);
    }
    return color;
}

vec4 shader_glass(in Material mat)
{
    vec4 diffuse    = get_color(base_map_id, mat);
    int  flags      = mat.material.flags;
    bool alpha_test = (flags & 0x1) != 0;

    vec3 bg_tint = mat.material.input2.rgb;
    vec4 perp    = mat.material.input3; // tint.rgb + brightness.a
    vec4 para    = mat.material.input4;

    vec3  view_world = normalize(camera_position - frag.position);
    float NdotV      = clamp(dot(frag.normal, view_world), 0.0, 1.0);
    float fresnel    = 1.0 - NdotV;

    /* What is behind is kept by the background tint; the reflection,
     * masked by the diffuse alpha, and the diffuse colour are added. As
     * alpha blending: dst * (1 - a) + src * a */
    float keep = dot(bg_tint, vec3(1.0 / 3.0));
    bool  has  = mat.material.input2.a > 0.5;
    vec3  add  = has ? diffuse.rgb : vec3(0.0);

#if USE_REFLECTIONS == 1
    vec3  reflect_dir = reflect(-view_world, frag.normal);
    vec3  refl        = get_cube_color(reflect_dir, mat).rgb;
    vec4  screen_g    = screen_reflection(frag.position, reflect_dir, 0.3);
    refl              = with_screen_reflection(refl, screen_g);
    vec3  refl_tint   = mix(para.rgb, perp.rgb, fresnel);
    float refl_str    = mix(para.a, perp.a, fresnel);
    add += refl * refl_tint * refl_str * (has ? diffuse.a : 1.0);
#endif

    add         = min(add, vec3(1.0));
    float alpha = max(1.0 - keep, max(add.r, max(add.g, add.b)));
    return vec4(add / max(alpha, 1.0 / 255.0), alpha);
}

vec4 shader_meter(in Material mat)
{
    vec4  mask      = get_color(base_map_id, mat);
    float value     = mat.material.input1.x;
    float transp    = mat.material.input1.y;
    vec3  gmin      = mat.material.input2.rgb;
    float bg_transp = mat.material.input2.a;
    vec3  gmax      = mat.material.input3.rgb;
    vec3  background = mat.material.input4.rgb;
    vec3  tint      = mat.material.input6.rgb;

    bool  filled   = mask.r <= value;
    float t        = value > 0.0 ? mask.r / value : 0.0;
    vec3  gradient = mix(gmin, gmax, t) * tint;
    vec3  color    = filled ? gradient : background;
    float alpha    = mask.a * (filled ? 1.0 - transp : 1.0 - bg_transp);
    return vec4(color, alpha);
}

vec4 shader_plasma(in Material mat)
{
    const uint secondary_map_id = 1u;

    float intensity_exp = mat.material.input1.x;
    float intensity     = mat.material.input1.y; // its source function
    vec4  perp          = mat.material.input2; // tint.rgb + brightness.a
    vec4  para          = mat.material.input3;
    vec4  pdir          = mat.material.input4; // anim_dir.xyz + inv_period
    vec4  sdir          = mat.material.input5;

    // Two noise maps scroll in opposite directions; their interference is
    // the moving plasma pattern. anim_dir.xy * inv_period gives tiles/sec.
    vec3  p_off = pdir.xyz * pdir.w * time;
    vec3  s_off = sdir.xyz * sdir.w * time;
    vec4  primary   = get_color_volume(base_map_id, frag.position, p_off, mat);
    vec4  secondary = get_color_volume(secondary_map_id, frag.position, s_off, mat);

    /* Each triangle a plate of its own: the view angle is taken against the
     * face, not the smoothed normal */
    vec3  face       = normalize(cross(dFdx(frag.position), dFdy(frag.position)));
    vec3  view_world = normalize(camera_position - frag.position);
    float NdotV      = abs(dot(face, view_world));
    float fresnel    = 1.0 - NdotV;

    vec3  tint = mix(para.rgb, perp.rgb, fresnel);
    float str  = mix(para.a, perp.a, fresnel);

    /* Two clouds of noise scroll through each other and multiply: bright
     * where both are, scaled up as the combiner did */
    float noise  = clamp(primary.r * secondary.r * 4.0, 0.0, 1.0);
    float plasma = pow(noise, max(intensity_exp, 0.01)) * intensity;
    vec3  color  = tint * plasma * str;

    return vec4(color, plasma);
}

vec3 ripple_normal(
    in uint map_id, in vec2 offset, in float repeats, in Material mat)
{
    vec2 uv = frag.tex * mat.maps[map_id].uv_scale;
    return get_color_with_offset(map_id, uv * (repeats - 1.0) + offset, mat)
               .rgb * 2.0 - 1.0;
}

vec3 ripple_layer(
    in uint  map_id,
    in float angle,
    in float velocity,
    in vec2  offset,
    in float repeats,
    in Material mat)
{
    vec2 dir = vec2(cos(angle), sin(angle));
    return ripple_normal(map_id, offset + dir * velocity * time, repeats, mat);
}

vec4 shader_water(in Material mat)
{
    const int ALPHA_MODULATES_REFLECT    = 0x1;
    const int COLOR_MODULATES_BACKGROUND = 0x2;
    const uint bump_map_id = 1u;

    int  flags         = mat.material.flags & 0x3;
    vec4 parallel      = mat.material.input2;
    vec4 perpendicular = mat.material.input3;

    /* Water base maps clamp rather than tile. */
    vec2 base_uv = frag.tex * mat.maps[base_map_id].uv_scale;
    vec4 base    = get_color_with_offset(
        base_map_id, clamp(base_uv, 0.0, 1.0) - base_uv, mat);

    /* Water is drawn twice. This half is multiplied into the background. */
    if((render_flags & RENDER_FLAG_WATER_MODULATE) != 0)
        return vec4(
            (flags & COLOR_MODULATES_BACKGROUND) != 0 ? base.rgb : vec3(1.0),
            1.0);

    // Up to four ripple layers, each with the angle, rate, offset, weight and
    // repeat count its entry in the shader's ripple block states.
    vec4 angles        = mat.material.input4;
    vec4 velocities    = mat.material.input5;
    vec4 contributions = mat.material.input6;
    vec4 repeats       = max(mat.material.input9, vec4(1.0));

    /* Unrolled by hand: indexing the layer arrays with a loop counter keeps
     * them in private memory on some mobile compilers. Every layer is sampled
     * whether it contributes or not: skipping one would make the texture
     * gradient undefined for the whole quad. */
    g_min_lod = mat.material.input10.x;
    vec3 bump_sum =
        contributions.x * ripple_layer(bump_map_id, angles.x, velocities.x,
                                       mat.material.input7.xy, repeats.x, mat)
        + contributions.y * ripple_layer(bump_map_id, angles.y, velocities.y,
                                         mat.material.input7.zw, repeats.y, mat)
        + contributions.z * ripple_layer(bump_map_id, angles.z, velocities.z,
                                         mat.material.input8.xy, repeats.z, mat)
        + contributions.w * ripple_layer(bump_map_id, angles.w, velocities.w,
                                         mat.material.input8.zw, repeats.w, mat);
    float weight = dot(contributions, vec4(1.0));
    g_min_lod = -1.0;
    vec3 bump_ts = weight > 0.0 && dot(bump_sum, bump_sum) > 1e-8
        ? normalize(bump_sum) : vec3(0.0, 0.0, 1.0);

    // tbn_matrix() columns are T/B/N so it transforms tangent -> world.
    vec3 view_world   = normalize(camera_position - frag.position);
    vec3 world_normal = normalize(tbn_matrix() * bump_ts);

    /* Linear in the view angle, as every other class here blends its
     * perpendicular and parallel pair. */
    float NdotV   = clamp(dot(world_normal, view_world), 0.0, 1.0);
    float fresnel = 1.0 - NdotV;

    /* Perpendicular at grazing, parallel head-on, as shader_environment and
     * the other classes here read the pair. brightness (alpha channel) is the
     * view-angle reflection strength, not a color scale. */
    vec3  tint     = mix(parallel.rgb, perpendicular.rgb, fresnel);
    float strength = mix(parallel.a,   perpendicular.a,   fresnel);

    if((flags & ALPHA_MODULATES_REFLECT) != 0)
        strength *= base.a;

    vec3 reflect_color = vec3(0.0);
#if USE_REFLECTIONS == 1
    vec3 reflect_dir = reflect(-view_world, world_normal);
    reflect_color = tint * get_cube_color(reflect_dir, mat).rgb;
#endif

    /* Added over the background, weighted by alpha. */
    return vec4(reflect_color, strength);
}

const uint MATERIAL_SENV = 1u;
const uint MATERIAL_SWAT = 2u;
const uint MATERIAL_SGLA = 3u;
const uint MATERIAL_SCHI = 4u;
const uint MATERIAL_SCEX = 5u;
const uint MATERIAL_SMET = 6u;
const uint MATERIAL_SOTR = 7u;
const uint MATERIAL_SPLA = 8u;
const uint MATERIAL_SOSO = 9u;

layout(location = 0) out vec4 final_color;
/* Opaque passes also write, for screen-space effects, the world normal
 * (octahedral, rg) and how much of the surface the fog leaves (b) */
layout(location = 1) out vec4 out_normal;

vec2 octahedral(vec3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 sides = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    vec2 e     = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * sides;
    return e * 0.5 + 0.5;
}

/* Which material paths this variant compiles. sotr and chicago are far heavier
 * than the rest — sotr especially, whose combiner register file sets the
 * register budget for every material sharing its binary — so they can be built
 * as their own programs. Unreferenced shader_* functions are dead-code
 * eliminated, so gating the dispatch is enough. */
#ifndef USE_BASE_MATERIALS
#define USE_BASE_MATERIALS 1
#endif

#ifndef USE_TRANSPARENT
#define USE_TRANSPARENT 1
#endif

#ifndef USE_SOSO
#define USE_SOSO (USE_BASE_MATERIALS && USE_MODEL_SHADERS)
#endif

/* HDR: the sky alone is brightened past SDR white */
vec4 sky_hdr(vec4 c)
{
    return (render_flags & RENDER_FLAG_SKY) != 0 && world.point_count.z > 1.0
        ? vec4(c.rgb * world.point_count.z, c.a) : c;
}

void main()
{
    /* Behind a mirror being drawn into: none of the reflection */
    if(MIRROR_CLIP && dot(mirror_plane.xyz, frag.position) < mirror_plane.w)
        discard;
    out_normal = vec4(octahedral(normalize(frag.normal)), 1.0, 1.0);
    Material material = mats.instance[frag.instanceId];

    uint material_id = get_material_id(material);
    vec4 color = vec4(0, 1, 0, 1);

    if(false) {}
#if USE_SOSO
    else if(material_id == MATERIAL_SOSO)
        color = shader_model(material);
#endif
#if USE_BASE_MATERIALS == 1
    else if(material_id == MATERIAL_SENV)
    {
        color = shader_environment(material);
    } else if(material_id == MATERIAL_SWAT)
    {
        color = shader_water(material);
    } else if(material_id == MATERIAL_SGLA)
    {
        color = shader_glass(material);
    } else if(material_id == MATERIAL_SMET)
    {
        color = shader_meter(material);
    } else if(material_id == MATERIAL_SPLA)
    {
        color = shader_plasma(material);
    }
#endif
#if USE_CHICAGO == 1
    else if(material_id == MATERIAL_SCHI || material_id == MATERIAL_SCEX)
    {
        final_color = sky_hdr(shader_chicago(material));
        return;
    }
#endif
#if USE_TRANSPARENT == 1
    else if(material_id == MATERIAL_SOTR)
    {
        final_color = sky_hdr(shader_transparent(material));
        return;
    }
#endif

    color = sky_hdr(color);
    if((render_flags & RENDER_FLAG_FOG) == 0)
    {
        final_color = color;
        return;
    }

    bool  fog_interior = (render_flags & RENDER_FLAG_INTERIOR) != 0;
    vec4  fog_props    = fog_interior
        ? world.fog.indoor_color : world.fog.outdoor_color;
    vec2  fog_range    = fog_interior
        ? world.fog.distances.xy : world.fog.distances.zw;
    vec4 fog_color = vec4(fog_props.xyz, 1);
    float fog_distance = length(frag.position - camera_position);
    fog_distance = (fog_distance - fog_range.x) / max(fog_range.y, 1.0);
    fog_distance = clamp(exp(-fog_distance * fog_props.w), 0, 1);
    if(material_id == MATERIAL_SWAT)
    {
        /* Both water halves fade to no-ops; the background is fogged already */
        final_color = (render_flags & RENDER_FLAG_WATER_MODULATE) != 0
            ? vec4(mix(vec3(1.0), color.rgb, fog_distance), 1.0)
            : vec4(color.rgb, color.a * fog_distance);
        return;
    }
    /* The eye's cluster names the fog plane everything is drawn with */
    int which = int(world.point_count.y);
    out_normal.b = fog_distance;
    if(which < 0)
    {
        final_color = mix(color, fog_color, 1 - fog_distance);
        return;
    }
    FogVolume volume = world.fogs[which];
    float planar     = (render_flags & RENDER_FLAG_SKY) != 0
        ? planar_fog_sky(volume, camera_position, normalize(frag.position - camera_position))
        : planar_fog(volume, camera_position, frag.position);
    vec4  planar_col = vec4(volume.color.rgb, 1);
    out_normal.b     = fog_distance * (1.0 - planar);
    /* The atmosphere is laid over the volume where it dominates */
    if((uint(volume.params.w) & 0x2u) != 0u)
        final_color = mix(mix(color, planar_col, planar), fog_color, 1 - fog_distance);
    else
        final_color = mix(mix(color, fog_color, 1 - fog_distance), planar_col, planar);
}
