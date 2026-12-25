/* Bind pose to animated pose by up to four model nodes; the includer
 * declares `uniform vec4 bones[192]` (each node's transform as three rows,
 * so 64 fit in 256 vertex uniform vectors) and `uniform int skinned` */
void skin_vertex(vec4 nodes, vec4 weights, inout vec4 local, inout vec3 n)
{
    float wsum = dot(weights, vec4(1.0));
    if(skinned == 0 || wsum <= 0.0)
        return;
    vec4 r0 = vec4(0.0), r1 = vec4(0.0), r2 = vec4(0.0);
    for(int k = 0; k < 4; k++)
    {
        int b = int(nodes[k]) * 3;
        r0 += bones[b] * weights[k];
        r1 += bones[b + 1] * weights[k];
        r2 += bones[b + 2] * weights[k];
    }
    r0 /= wsum;
    r1 /= wsum;
    r2 /= wsum;
    local = vec4(dot(r0, local), dot(r1, local), dot(r2, local), local.w);
    n     = vec3(dot(r0.xyz, n), dot(r1.xyz, n), dot(r2.xyz, n));
}
