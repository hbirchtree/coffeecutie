/* Lights and fog of the world, see materials::world_data */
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

/* As main() of the uber shaders has it, for what is drawn without them */
vec3 fogged(vec3 color, vec3 eye, vec3 p, bool interior)
{
    vec4  props = interior ? world.fog.indoor_color : world.fog.outdoor_color;
    vec2  range = interior ? world.fog.distances.xy : world.fog.distances.zw;
    float clear = clamp(exp(-(distance(p, eye) - range.x) / max(range.y, 1.0) * props.w), 0.0, 1.0);
    int   which = int(world.point_count.y);
    if(which < 0)
        return mix(props.rgb, color, clear);
    FogVolume volume = world.fogs[which];
    float     planar = planar_fog(volume, eye, p);
    if((uint(volume.params.w) & 0x2u) != 0u)
        return mix(props.rgb, mix(color, volume.color.rgb, planar), clear);
    return mix(mix(props.rgb, color, clear), volume.color.rgb, planar);
}
