/* Sway of a plant that stands at `root`: its height bends it over, and what
 * flutters (leaves) also moves on its own. Every rate is a whole number of
 * turns of the phase, which wraps. */
vec3 wind_sway(in uint wind, in vec3 root, in vec3 at)
{
    if((wind & 0xFFFF0000u) == 0u)
        return vec3(0.0);
    const vec2 along = vec2(0.8, 0.6);
    float phase   = float(wind & 0xFFFFu) * (6.2831853 / 65536.0);
    float bend    = float((wind >> 16) & 0xFFu) * (0.05 / 255.0);
    float flutter = float(wind >> 24) * (0.05 / 255.0);
    float place   = dot(root.xy, vec2(0.37, 0.23));
    float height  = max(at.z - root.z, 0.0);

    /* Gusts roll over the map, the plant swings within them */
    float gust  = 0.65 + 0.35 * sin(phase * 7.0 - dot(root.xy, along) * 0.25);
    float swing = 0.55 + 0.3 * sin(phase * 17.0 + place) + 0.15 * sin(phase * 41.0 + place * 2.3);
    float side  = 0.35 * sin(phase * 23.0 + place * 1.7);
    vec3  sway  = vec3((along * swing + vec2(-along.y, along.x) * side) * gust * bend * height * height, 0.0);

    vec3 leaf = vec3(
        sin(phase * 97.0 + dot(at, vec3(3.1, 1.7, 2.3))),
        sin(phase * 113.0 + dot(at, vec3(1.3, 3.7, 1.9))),
        sin(phase * 131.0 + dot(at, vec3(2.9, 2.1, 1.1))));
    return sway + leaf * flutter * gust;
}
