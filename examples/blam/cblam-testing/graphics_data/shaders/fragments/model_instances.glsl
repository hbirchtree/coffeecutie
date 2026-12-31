#ifndef MODEL_INSTANCES_GLSL
#define MODEL_INSTANCES_GLSL

#include "block_instances.glsl"

/* PerInstanceData in rendering.cpp */
struct InstanceData {
    mat4 transform;
    int  bone_base;
    int  light_layer; /* the lightmap under the object */
    uint light_uv;
    uint light_dir;
    uvec2 cut_bones; /* clipped away: a player's own body above its legs */
    float inflate; /* out along the normals, wu */
    uint  wind; /* phase:16, bend:8, flutter:8, see wind.glsl */
    uvec4 change_colors; /* the object's own A..D, rgb8 with bit 24 set */
    vec4  relief; /* height map layer or -1, or -2 for leaves, plus half of how much it rounds; wu to peaks, uv scale */
};

layout(binding = 0, std140) uniform MatrixStore
{
    InstanceData data[BLOCK_INSTANCES];
} matrices;

#endif
