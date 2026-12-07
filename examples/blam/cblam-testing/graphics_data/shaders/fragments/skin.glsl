/* Bind pose to animated pose by up to four model nodes; the includer
 * declares `uniform mat4 bones[64]` and `uniform int skinned` */
void skin_vertex(vec4 nodes, vec4 weights, inout vec4 local, inout vec3 n)
{
    float wsum = dot(weights, vec4(1.0));
    if(skinned == 0 || wsum <= 0.0)
        return;
    mat4 skin = (bones[int(nodes.x)] * weights.x +
                 bones[int(nodes.y)] * weights.y +
                 bones[int(nodes.z)] * weights.z +
                 bones[int(nodes.w)] * weights.w) / wsum;
    local = skin * local;
    n     = mat3(skin) * n;
}
