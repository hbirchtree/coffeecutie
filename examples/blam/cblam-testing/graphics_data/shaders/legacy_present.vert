#version 100

/* The scaled world stretched over the window (GL ES 2) */
attribute vec2 pos;
attribute vec2 tex;

varying vec2 frag_tex;

void main()
{
    frag_tex    = tex;
    gl_Position = vec4(pos * 2.0 - 1.0, 0.0, 1.0);
}
