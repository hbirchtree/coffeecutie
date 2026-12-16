#version 100

#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

varying vec3 in_normal;
varying vec3 in_view_dir;

varying vec3 in_color;
varying float in_clip;

uniform vec4 material; /* Over the vertex colour; a = how metallic */
/* What surrounds it where the screen has nothing to reflect */
uniform vec3 horizon;
uniform vec3 sun_dir;

vec3 environment(vec3 dir)
{
    /* Dimmer overhead, dimmer still at the feet */
    float sky    = mix(1.1, 0.5, clamp(dir.z, 0.0, 1.0));
    float ground = mix(0.45, 0.2, clamp(-dir.z, 0.0, 1.0));
    return horizon * mix(ground, sky, smoothstep(-0.1, 0.15, dir.z));
}

#ifdef GL_FRAGMENT_PRECISION_HIGH
varying vec3 in_position;

/* The last frame's opaque world, as in shaders_common_uber.glsl */
uniform mat4            ssr_prev_camera;
uniform vec4            ssr_params;
uniform vec4            bounds; /* The monitor's centre and radius */
uniform sampler2D       ssr_color;
uniform highp sampler2D ssr_depth;

/* Screen position, wu behind the surface seen there, and clip w */
vec4 probe(vec3 p)
{
    vec4  clip  = ssr_prev_camera * vec4(p, 1.0);
    vec3  ndc   = clip.xyz / clip.w;
    vec2  uv    = ndc.xy * 0.5 + 0.5;
    float ray   = ssr_params.y > 0.5 ? ndc.z : ndc.z * 0.5 + 0.5;
    float scene = texture2D(ssr_depth, uv).r;
    /* Reversed depth: 0 is the sky */
    return vec4(uv, clip.w * (1.0 - ray / max(scene, 1e-7)), clip.w);
}

vec4 screen_reflection(vec3 dir)
{
    if(ssr_params.x < 0.5)
        return vec4(0.0);
    const int   STEPS     = 12;
    const float THICKNESS = 0.4; /* wu a hit may lie behind the ray */
    vec3        eye       = in_position + in_view_dir;
    vec3        p         = in_position;
    float       stride    = 0.15;
    for(int i = 0; i < STEPS; i++)
    {
        p += dir * stride;
        vec4 at   = probe(p);
        vec2 edge = min(at.xy, 1.0 - at.xy);
        if(at.w <= 0.0 || min(edge.x, edge.y) < 0.0)
            break;
        /* The last frame's monitor is in there too, not to be reflected */
        vec3 seen = mix(p, eye, at.z / at.w);
        if(at.z > 0.0 && at.z < THICKNESS + stride &&
           distance(seen, bounds.xyz) > bounds.w)
        {
            vec3 half_step = dir * stride;
            for(int j = 0; j < 4; j++)
            {
                half_step *= 0.5;
                p += at.z > 0.0 ? -half_step : half_step;
                at = probe(p);
            }
            /* Still far from the surface: the ray went behind it, not in */
            float missed = smoothstep(0.25, 0.6, abs(at.z) / stride);
            float far    = float(i) / float(STEPS);
            return vec4(
                texture2D(ssr_color, at.xy).rgb,
                clamp(min(edge.x, edge.y) * 10.0, 0.0, 1.0) * (1.0 - far * far) * (1.0 - missed));
        }
        stride *= 1.4;
    }
    return vec4(0.0);
}
#endif

void main()
{
    if(in_clip < 0.0)
        discard;
    /* Painted colours are paler as metal; white stays as it is */
    vec3  albedo  = min(material.rgb * mix(in_color, vec3(1.0), 0.45), 1.0);
    vec3  normal  = normalize(in_normal);
    vec3  view    = normalize(in_view_dir);
    float facing  = max(dot(normal, view), 0.0);
    vec3  dir     = reflect(-view, normal);
    vec3  around  = environment(dir);
#ifdef GL_FRAGMENT_PRECISION_HIGH
    vec4 screen = screen_reflection(dir);
    around      = mix(around, screen.rgb, screen.a);
#endif
    float sun     = pow(max(dot(dir, sun_dir), 0.0), 40.0);
    float rim     = pow(1.0 - facing, 5.0);
    vec3  fresnel = mix(albedo, vec3(1.0), rim);
    /* Headlight: lit from the viewer, so it reads the same in any space */
    vec3 base    = albedo * (0.25 + 0.75 * facing);
    gl_FragColor = vec4(mix(base, around * fresnel, material.a) + sun * material.a * 0.8, 1.0);
}
