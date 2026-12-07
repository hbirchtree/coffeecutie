#version 100

precision mediump float;

varying vec2 in_tex;

uniform sampler2D picture;

void main()
{
    gl_FragColor = vec4(texture2D(picture, in_tex).rgb, 1.0);
}
