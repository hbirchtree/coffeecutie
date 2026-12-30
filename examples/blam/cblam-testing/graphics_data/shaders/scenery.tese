#version 460 core
#extension GL_GOOGLE_include_directive : enable
/* Rounds a model's triangles (curved PN triangles, Vlachos et al. 2001) and
 * moves them by the texture pack's height map */

layout(triangles, fractional_odd_spacing, ccw) in;

#include "fragments/model_instances.glsl"

layout(location = 1) uniform mat4 camera;
layout(location = 61) uniform vec4 relief_params; /* x = 1 rounds, y = scale of the heights */
layout(location = 62, binding = 23) uniform highp sampler2DArray relief_maps;

layout(location = 0) in FragData {
    vec3 position;
    vec2 tex;
    vec3 tangent;
    vec3 binormal;
    vec3 normal;
    vec2 light_tex;
    flat int instanceId;
} ctrl[];
layout(location = 7) in vec4  ctrl_weld[];
layout(location = 8) in vec3 ctrl_relief[];

layout(location = 0) out FragData {
    vec3 position;
    vec2 tex;
    vec3 tangent;
    vec3 binormal;
    vec3 normal;
    vec2 light_tex;
    flat int instanceId;
} frag;

out gl_PerVertex {
    vec4 gl_Position;
#ifndef GL_ES
    float gl_ClipDistance[1];
#endif
};

/* The edge's control point near `a`: off the straight line to `b` as far as
 * the normal at `a` leans. Hard corners (weight 0) stay straight, and so does
 * an edge whose normal leans so far that it was only smoothed over a corner */
vec3 edge_point(in int a, in int b)
{
    vec3  edge = ctrl[b].position - ctrl[a].position;
    float rise = dot(edge, ctrl_weld[a].xyz);
    float lean = abs(rise) / max(length(edge), 1e-6);
    float keep = min(ctrl_weld[a].w, ctrl_weld[b].w) * (1.0 - smoothstep(0.4, 0.7, lean)) * relief_params.x;
    return ctrl[a].position + (edge - ctrl_weld[a].xyz * rise * keep) / 3.0;
}

#define MIX(field) (ctrl[0].field * w.x + ctrl[1].field * w.y + ctrl[2].field * w.z)

void main()
{
    vec3 w = gl_TessCoord;
    vec3 p0 = ctrl[0].position, p1 = ctrl[1].position, p2 = ctrl[2].position;
    vec3 b01 = edge_point(0, 1), b10 = edge_point(1, 0);
    vec3 b12 = edge_point(1, 2), b21 = edge_point(2, 1);
    vec3 b20 = edge_point(2, 0), b02 = edge_point(0, 2);
    vec3 rim    = (b01 + b10 + b12 + b21 + b20 + b02) / 6.0;
    vec3 middle = rim + (rim - (p0 + p1 + p2) / 3.0) * 0.5;

    /* Both triangles at an edge have to land on the same bits there, so what
     * they share is summed the same way round for either */
    precise vec3 corners = p0 * (w.x * w.x * w.x) + p1 * (w.y * w.y * w.y) + p2 * (w.z * w.z * w.z);
    precise vec3 edges   = (b01 * (w.x * w.x * w.y) + b10 * (w.y * w.y * w.x)) +
                         (b12 * (w.y * w.y * w.z) + b21 * (w.z * w.z * w.y)) +
                         (b20 * (w.z * w.z * w.x) + b02 * (w.x * w.x * w.z));
    precise vec3 position = corners + edges * 3.0 + middle * (6.0 * w.x * w.y * w.z);

    precise vec2 tex = MIX(tex);
    frag.tex        = tex;
    frag.instanceId = ctrl[0].instanceId;

    vec4  relief = matrices.data[ctrl[0].instanceId].relief;
    precise vec3 bent = ctrl_relief[0] * w.x + ctrl_relief[1] * w.y + ctrl_relief[2] * w.z;
    float weight = bent.x * relief.y * relief_params.y;
    if(relief.x >= 0.0 && weight > 0.0)
    {
        /* The mip whose texels are as far apart as the vertices; heights reach
         * a fiftieth of the texture's width (TexturePack::relief_max) */
        float span = bent.z / (relief.y * 50.0) * float(textureSize(relief_maps, 0).x);
        float lod = log2(max(span, 1.0));
        /* Less the coarse shape, which the mesh has already: it only swells or sinks whole parts */
        const float COARSE = 4.0;
        vec3  at  = vec3(tex * relief.zw, relief.x);
        precise float h = lod < COARSE ? textureLod(relief_maps, at, lod).r - textureLod(relief_maps, at, COARSE).r : 0.0;
        precise vec3 out_dir = normalize(ctrl_weld[0].xyz * w.x + ctrl_weld[1].xyz * w.y + ctrl_weld[2].xyz * w.z);
        position += out_dir * (h * 2.0) * weight;
    }

    frag.position  = position;
    frag.tangent   = MIX(tangent);
    frag.binormal  = MIX(binormal);
    frag.normal    = MIX(normal);
    frag.light_tex = MIX(light_tex);
    gl_Position    = camera * vec4(position, 1.0);
#ifndef GL_ES
    gl_ClipDistance[0] = bent.y;
#endif
}
