#version 460 core
#extension GL_GOOGLE_include_directive : enable

#define CSM_BINDING 9
#include "fragments/cascaded_shadows.glsl"
#include "fragments/render_flags.glsl"
#include "fragments/world.glsl"

layout(location = 0) in vec3 color;
layout(location = 1) in vec3 lit;
layout(location = 2) flat in vec3 ground;

layout(location = 4) uniform vec4 seen_from;
layout(location = 5) uniform vec4 sun;
layout(location = 31) uniform int render_flags;

layout(location = 0) out vec4 out_color;

void main()
{
    /* A blade is in the shadow its root is in, as cast_shadow() has it */
    float sunlit = smoothstep(0.15, 0.45, dot(lit, vec3(0.299, 0.587, 0.114)));
    float hidden = sunlit > 0.0
        ? cascade_occlusion(ground, vec3(0.0, 0.0, 1.0), sun.xyz, seen_from.xyz) * csm_params.y
        : 0.0;
    out_color = vec4(clamp(color * lit * (1.0 - hidden * sunlit), 0.0, 1.0), 1.0);
    if((render_flags & RENDER_FLAG_FOG) != 0)
        out_color.rgb = fogged(out_color.rgb, seen_from.xyz, ground, (render_flags & RENDER_FLAG_INTERIOR) != 0);
}
