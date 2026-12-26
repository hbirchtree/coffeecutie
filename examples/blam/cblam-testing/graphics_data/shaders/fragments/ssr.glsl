/* Screen-space reflections from the last frame's opaque world. The
 * includer declares SCREEN_SAMPLERS, camera_position, ssr_prev_camera,
 * ssr_params (x on, y 1 for clip-control 0..1 depth), ssr_color, ssr_depth */
/* The last frame's surface the reflected ray meets, by marching it in world
 * space and checking each step against that frame's depth; alpha is how
 * much to trust it, fading at the screen's edges and with distance */
vec4 screen_reflection_traced(vec3 origin, vec3 dir, float clearance)
{
    if(ssr_params.x < 0.5)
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
/* Only the constant guards the trace: GL ES counts a sampler referenced
 * anywhere else as used, even where it never runs */
vec4 screen_reflection(vec3 origin, vec3 dir, float clearance)
{
    vec4 found = vec4(0.0);
    if(SCREEN_SAMPLERS)
        found = screen_reflection_traced(origin, dir, clearance);
    return found;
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
