/* A unit normal folded onto the octahedron, 0..1 (the normal buffer's rg) */
vec2 octahedral(vec3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    vec2 sides = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    vec2 e     = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * sides;
    return e * 0.5 + 0.5;
}
