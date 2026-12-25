#version 460 core
#extension GL_GOOGLE_include_directive : enable
/* Shadow casters: position only, whatever else the vertex format carries */
layout(location=0) in vec3 position;
layout(location=5) in vec4 bone_nodes;
layout(location=6) in vec4 bone_weights;

layout(location=0) uniform mat4 light;
layout(location=4) uniform mat4 model;
/* Units cast as drawn; same slots as h3.vert */
layout(location=250) uniform int skinned;
layout(location=512) uniform vec4 bones[192];

#include "fragments/skin.glsl"

void main()
{
    vec4 local = vec4(position, 1.0);
    vec3 n     = vec3(0.0);
    skin_vertex(bone_nodes, bone_weights, local, n);
    gl_Position = light * model * local;
}
