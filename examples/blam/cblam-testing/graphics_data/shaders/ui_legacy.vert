#version 100
precision highp float;

/* ES2 counterpart of ui.vert: each quad's instance data comes per vertex */
attribute vec2 position;
attribute vec2 tex_coord;
attribute vec4 color;
attribute vec4 tex_scale_offset;
attribute vec4 params; /* flags, meter fill */
attribute vec4 empty;  /* meters: the unlit color */

uniform mat3 screen_scale;

varying vec2 frag_tex;
varying vec4 frag_color;
varying vec4 frag_params;
varying vec4 frag_empty;

bool flag(float bit)
{
    return mod(floor(params.x / bit), 2.0) > 0.5;
}

/* The quad's flags as one mode, so pixels need not decode them */
float mode()
{
    if(flag(4.0))
        return flag(128.0) ? 1.0 : 2.0;
    if(flag(2.0))
        return 3.0;
    if(flag(8.0))
        return 4.0;
    if(flag(16.0))
        return 5.0;
    if(flag(1.0))
        return 6.0;
    return 0.0;
}

void main()
{
    gl_Position = vec4((screen_scale * vec3(position, 1.0)).xy, 0.0, 1.0);
    frag_tex    = tex_coord * tex_scale_offset.xy + tex_scale_offset.zw;
    frag_color  = color;
    frag_params = vec4(params.x, params.y, mode(), params.w);
    frag_empty  = empty;
}
