#version 100

precision highp float;

attribute vec3 pos;
attribute vec2 tex;

varying vec2 in_tex;

uniform mat4 camera;
uniform mat4 model;

void main()
{
    in_tex      = tex;
    gl_Position = camera * model * vec4(pos, 1.0);
}
