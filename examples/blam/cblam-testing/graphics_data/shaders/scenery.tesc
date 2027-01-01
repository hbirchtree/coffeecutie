#version 460 core
/* Picks how finely a model's triangles are cut, from their size on screen */

layout(vertices = 3) out;

layout(location = 0) in FragData {
    vec3 position;
    vec2 tex;
    vec3 tangent;
    vec3 binormal;
    vec3 normal;
    vec2 light_tex;
    flat int instanceId;
} vert[];
layout(location = 7) in vec4  weld[];
layout(location = 8) in vec4 relief_seams[]; /* x = how far it moves, or 128 up if not, yzw = its seams */

in gl_PerVertex {
    vec4 gl_Position;
#ifndef GL_ES
    float gl_ClipDistance[1];
#endif
} gl_in[gl_MaxPatchVertices];

layout(location = 0) out FragData {
    vec3 position;
    vec2 tex;
    vec3 tangent;
    vec3 binormal;
    vec3 normal;
    vec2 light_tex;
    flat int instanceId;
} ctrl[];
layout(location = 7) out vec4  ctrl_weld[];
/* x = 1 where height maps do not move it, y = gl_ClipDistance, z = wu between the
 * vertices made around it. gl_out stays unused:
 * drivers want its members the same on both sides, and the translator to GLSL
 * writes them out on one */
layout(location = 8) out vec3 ctrl_relief[];
/* 1 for the edge opposite each corner that has to stay put, w = how far the rest moves */
layout(location = 9) patch out vec4 seams;

/* x = pixels a world unit covers at depth 1, y = pixels an edge is cut to,
 * z = most cuts of an edge */
layout(location = 60) uniform vec4 tessellation;

/* Of the edge alone, so the triangles on both sides agree */
float edge_level(in int a, in int b)
{
    float depth  = max(0.5 * (gl_in[a].gl_Position.w + gl_in[b].gl_Position.w), 0.05);
    float pixels = distance(vert[a].position, vert[b].position) * tessellation.x / depth;
    return clamp(pixels / tessellation.y, 1.0, tessellation.z);
}

/* The ends of a seam share a bit, see model_weld::weld */
float seam(in int a, in int b)
{
    uvec3 shared_bits = uvec3(relief_seams[a].yzw * 255.0 + 0.5) & uvec3(relief_seams[b].yzw * 255.0 + 0.5);
    return any(notEqual(shared_bits, uvec3(0u))) ? 1.0 : 0.0;
}

void main()
{
#define ID gl_InvocationID
    ctrl[ID].position   = vert[ID].position;
    ctrl[ID].tex        = vert[ID].tex;
    ctrl[ID].tangent    = vert[ID].tangent;
    ctrl[ID].binormal   = vert[ID].binormal;
    ctrl[ID].normal     = vert[ID].normal;
    ctrl[ID].light_tex  = vert[ID].light_tex;
    ctrl[ID].instanceId = vert[ID].instanceId;
    ctrl_weld[ID]       = weld[ID];
    ctrl_relief[ID]     = vec3(
        step(0.501, relief_seams[ID].x), 1.0, tessellation.y * max(gl_in[ID].gl_Position.w, 0.05) / tessellation.x);
#ifndef GL_ES
    ctrl_relief[ID].y = gl_in[ID].gl_ClipDistance[0];
#endif

    if(ID == 0)
    {
        /* Behind the eye, or a seat's own body kept to its shadows */
        bool gone = all(lessThanEqual(
            vec3(gl_in[0].gl_Position.w, gl_in[1].gl_Position.w, gl_in[2].gl_Position.w), vec3(0.0)));
        vec3 level = gone ? vec3(0.0) : vec3(edge_level(1, 2), edge_level(2, 0), edge_level(0, 1));
        seams = vec4(seam(1, 2), seam(2, 0), seam(0, 1), mod(floor(relief_seams[0].x * 255.0 + 0.5), 128.0) / 127.0);
        gl_TessLevelOuter[0] = level.x;
        gl_TessLevelOuter[1] = level.y;
        gl_TessLevelOuter[2] = level.z;
        gl_TessLevelInner[0] = max(level.x, max(level.y, level.z));
    }
}
