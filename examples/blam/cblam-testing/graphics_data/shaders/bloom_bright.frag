#version 100

precision highp float;
precision highp sampler2D;

varying vec2 in_tex;

/* What blooms: light well over its surroundings, so a bright plain does not */
uniform sampler2D source;
uniform sampler2D surroundings;
/* Exposure, the least that blooms, how far over its surroundings it fully blooms */
uniform vec3 bloom_curve;

float luma(vec3 c)
{
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

void main()
{
    vec3  c    = max(texture2D(source, in_tex).rgb, vec3(0.0));
    float l    = luma(c) * bloom_curve.x;
    float s    = luma(max(texture2D(surroundings, in_tex).rgb, vec3(0.0))) * bloom_curve.x;
    float over = max(l - bloom_curve.y, 0.0) * smoothstep(0.0, bloom_curve.z, l - s);
    gl_FragColor = vec4(c * (over / max(l, 1e-4)), 1.0);
}
