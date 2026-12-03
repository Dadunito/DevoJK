#version 450
#extension GL_GOOGLE_include_directive : require

#include "global.h"

// Motion blur, pass 3: the longest tile motion among each tile and its eight neighbours

layout(set = 0, binding = 0) uniform sampler2D tile_texture;

layout(location = 0) in vec2 frag_tex_coord;
layout(location = 0) out vec2 out_velocity;

void main()
{
	ivec2 t = ivec2( gl_FragCoord.xy );
	ivec2 size = textureSize( tile_texture, 0 );

	vec2 best = vec2( 0.0 );
	float bestLen = 0.0;
	for ( int y = -1; y <= 1; y++ ) {
		for ( int x = -1; x <= 1; x++ ) {
			ivec2 p = t + ivec2( x, y );
			if ( any( lessThan( p, ivec2( 0 ) ) ) || any( greaterThanEqual( p, size ) ) )
				continue;
			vec2 v = texelFetch( tile_texture, p, 0 ).rg;
			float l = dot( v, v );
			if ( l > bestLen ) {
				bestLen = l;
				best = v;
			}
		}
	}

	out_velocity = best;
}
