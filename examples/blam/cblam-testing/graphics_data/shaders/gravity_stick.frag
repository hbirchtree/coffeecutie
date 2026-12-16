#version 100

#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif

varying vec3 in_color;
varying vec3 in_normal;
varying vec3 in_view_dir;

const vec3 gold = vec3(1.0, 0.76, 0.33);

/* Lit from the viewer, with the gates' gold along its edges */
void main()
{
    float facing = abs(dot(normalize(in_normal), normalize(in_view_dir)));
    vec3  base   = in_color * (0.35 + 0.65 * facing);
    float glint  = pow(facing, 24.0) * 0.4;
    float rim    = pow(1.0 - facing, 3.0) * 0.5;
    gl_FragColor = vec4(base + vec3(glint) + gold * rim, 1.0);
}
