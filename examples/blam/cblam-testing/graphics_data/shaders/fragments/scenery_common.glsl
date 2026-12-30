/* Shared scenery (mod2) vertex shader. Define VERTEX_XBOX before including to
 * decode the compressed Xbox vertex format; otherwise the uncompressed PC
 * format is used. Both feed the same skinning + transform path. */

#extension GL_GOOGLE_include_directive : enable
#include "model_instances.glsl"
#include "wind.glsl"

layout(location = 0) in vec3 position;
layout(location = 1) in vec2 tex;

#ifdef VERTEX_XBOX
/* Xbox: normals are packed 11_11_10, node indices are u8 (and *3 encoded),
 * and there is a single u16 weight (the second is 1 - weight0). */
layout(location = 2) in uint  i_normal;
layout(location = 3) in uint  i_binormal;
layout(location = 4) in uint  i_tangent;
layout(location = 5) in uvec2 i_node_indices;
layout(location = 6) in uint  i_node_weight0;
#else
layout(location = 2) in vec3  i_normal;
layout(location = 3) in vec3  i_binormal;
layout(location = 4) in vec3  i_tangent;
layout(location = 5) in uvec2 i_node_indices; /* bone indices (node0, node1) */
layout(location = 6) in vec2  i_node_weights; /* blend weights */
#endif

#ifdef TESSELLATED
/* ModelCache's weld stream: the one normal of all vertices at this spot, how
 * much it rounds the surface, and how much height maps move it */
layout(location = 7) in vec4  i_weld;
layout(location = 8) in float i_relief;
#endif

layout(location = 1) uniform mat4 camera;

layout(binding = 3, std140) uniform BoneMatrices
{
    mat4 bones[256];
} bone_store;

layout(location = 31) uniform int render_flags;
const int RENDER_FLAG_BONES = 0x8;
const int RENDER_FLAG_SHADOW_PASS = 0x20000;
/* light_layer of a seat's own body: drawn into its shadows only */
const int LIGHT_LAYER_SHADOW_ONLY = 0x40000000;

layout(location = 0) out FragData {
    vec3 position;
    vec2 tex;
    vec3 tangent;
    vec3 binormal;
    vec3 normal;
    vec2 light_tex;
    flat int instanceId;
} frag;
#ifdef TESSELLATED
layout(location = 7) out vec4 weld;
layout(location = 8) out float relief_weight;
#endif

out gl_PerVertex {
    vec4 gl_Position;
#ifndef GL_ES
    float gl_ClipDistance[1];
#endif
};

#include "unpack_uvec3.glsl"

void main()
{
    mat4 transform = matrices.data[gl_InstanceID].transform;
    int  bone_base = matrices.data[gl_InstanceID].bone_base;

#ifdef VERTEX_XBOX
    vec3  normal       = normalize(unpack_uvec3(i_normal));
    vec3  binormal     = normalize(unpack_uvec3(i_binormal));
    vec3  tangent      = normalize(unpack_uvec3(i_tangent));
    uvec2 node_indices = i_node_indices / 3u;
    /* Xbox stores node indices *3 and the weight normalized to 32767 (not
     * 65535). Single-bound verts have weight0=32767 -> w0=1, w1=0, so the
     * unused (sentinel) second node contributes nothing. */
    float w0           = clamp(float(i_node_weight0) / 32767.0, 0.0, 1.0);
    vec2  node_weights = vec2(w0, 1.0 - w0);
#else
    vec3  normal       = i_normal;
    vec3  binormal     = i_binormal;
    vec3  tangent      = i_tangent;
    uvec2 node_indices = i_node_indices;
    vec2  node_weights = i_node_weights;
#endif

    vec4 local_pos    = vec4(position, 1.0);
    vec4 local_normal = vec4(normal, 0.0);
    vec4 local_tan    = vec4(tangent, 0.0);
    vec4 local_bin    = vec4(binormal, 0.0);
#ifdef TESSELLATED
    vec4 local_weld   = vec4(i_weld.xyz, 0.0);
#endif

#if USE_SKINNING == 1
    if(bone_base >= 0 && (render_flags & RENDER_FLAG_BONES) != 0)
    {
        mat4 b0 = bone_store.bones[bone_base + int(node_indices.x)];
        mat4 b1 = bone_store.bones[bone_base + int(node_indices.y)];
        mat4 skin = b0 * node_weights.x + b1 * node_weights.y;
        local_pos    = skin * local_pos;
        local_normal = skin * local_normal;
        local_tan    = skin * local_tan;
        local_bin    = skin * local_bin;
#ifdef TESSELLATED
        local_weld   = skin * local_weld;
#endif
    }
#endif

    /* A shield's shell stands off the body */
    local_pos.xyz += normalize(local_normal.xyz) * matrices.data[gl_InstanceID].inflate;

#ifndef GL_ES
    /* Whichever bone a vertex mostly follows decides if it is cut */
    uvec2 cut      = matrices.data[gl_InstanceID].cut_bones;
    uint  dominant = node_weights.x >= node_weights.y ? node_indices.x : node_indices.y;
    bool  hidden   = dominant < 32u ? ((cut.x >> dominant) & 1u) != 0u
                   : dominant < 64u ? ((cut.y >> (dominant - 32u)) & 1u) != 0u
                                    : false;
    gl_ClipDistance[0] = hidden ? -1.0 : 1.0;
#endif

    vec4 world_pos = transform * local_pos;
    world_pos.xyz += wind_sway(matrices.data[gl_InstanceID].wind, transform[3].xyz, world_pos.xyz);
    frag.tex        = tex;
    frag.instanceId = gl_InstanceID;
    frag.tangent    = (transform * local_tan).xyz;
    frag.binormal   = (transform * local_bin).xyz;
    frag.normal     = (transform * local_normal).xyz;
    frag.position   = world_pos.xyz;
    gl_Position     = camera * world_pos;
#ifdef TESSELLATED
    weld          = vec4(normalize((transform * local_weld).xyz), i_weld.w);
    relief_weight = i_relief;
#endif
    if(matrices.data[gl_InstanceID].light_layer == LIGHT_LAYER_SHADOW_ONLY &&
       (render_flags & RENDER_FLAG_SHADOW_PASS) == 0)
        gl_Position = vec4(0.0);
}
