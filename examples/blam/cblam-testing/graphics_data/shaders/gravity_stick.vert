#version 100

precision highp float;

attribute vec3 pos;
attribute vec4 color;
attribute vec3 normal;

varying vec3 in_color;
varying vec3 in_normal;
varying vec3 in_view_dir;

uniform mat4 camera;
uniform mat4 model;
uniform vec3 eye;

void main()
{
    vec4 world  = model * vec4(pos, 1.0);
    in_color    = color.rgb;
    /* Unorm u16; the model matrix only turns and scales evenly */
    in_normal   = (model * vec4(normal * 2.0 - 1.0, 0.0)).xyz;
    in_view_dir = eye - world.xyz;
    gl_Position = camera * world;
}
