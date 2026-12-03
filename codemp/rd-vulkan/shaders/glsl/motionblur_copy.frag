#version 450

// Motion blur, last pass: the blurred picture back into the main colour buffer

layout(set = 0, binding = 0) uniform sampler2D result_texture;

layout(location = 0) in vec2 frag_tex_coord;
layout(location = 0) out vec4 out_color;

void main()
{
	out_color = texelFetch( result_texture, ivec2( gl_FragCoord.xy ), 0 );
}
