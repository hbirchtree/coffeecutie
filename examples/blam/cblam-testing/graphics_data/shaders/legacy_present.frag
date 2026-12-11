#version 100
precision mediump float;

varying vec2 frag_tex;

uniform sampler2D source;

void main()
{
    gl_FragColor = vec4(texture2D(source, frag_tex).rgb, 1.0);
}
