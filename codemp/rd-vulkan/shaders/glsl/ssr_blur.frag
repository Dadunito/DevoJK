#version 450
#extension GL_GOOGLE_include_directive : require

#include "global.h"

/*
DevoJK: screen-space reflections, pass 2 - the finished reflections blurred, once along x
and once along y (push.params.xy = the direction).

The blur works on the result - colour and trust together - not on the picture the rays
looked into: that is what turns the borders between "found" and "not found", and the
grain of the trace's offset steps, into smooth gradients.

How wide depends on how far behind the mirror the reflected thing is (see ssr_rays.frag):
right at the surface hardly at all, far away over 20 pixels to each side. One width for
everything washed out the small reflections of far-off lamps.

It stays on the surface it started on: 1 / depth runs straight along the screen on any
flat surface, so each sample's depth can be foretold, and samples that lie elsewhere (the
floor behind a pillar, the wall above the floor) count for nothing.
*/

layout(set = 0, binding = 0) uniform sampler2D depth_texture;		// eye depth, 0 = sky
layout(set = 1, binding = 0) uniform sampler2D reflect_texture;		// the pass before

layout(location = 0) in vec2 frag_tex_coord;
layout(location = 0) out vec4 out_color;

layout(push_constant) uniform SSRParams {
	vkSSR_t push;
};

// 1 / eye depth under a reflection pixel (at its place times the sizes' ratio), 0 = sky
float inv_depth( ivec2 p )
{
	ivec2 full = textureSize( depth_texture, 0 );
	vec2 ratio = vec2( full ) / vec2( textureSize( reflect_texture, 0 ) );
	float d = texelFetch( depth_texture, min( ivec2( vec2( p ) * ratio ), full - 1 ), 0 ).r;
	return d > 0.0 ? 1.0 / d : 0.0;
}

void main()
{
	ivec2 p = ivec2( gl_FragCoord.xy );
	ivec2 last = textureSize( reflect_texture, 0 ) - 1;
	ivec2 axis = ivec2( push.params.xy );
	vec4 here = texelFetch( reflect_texture, p, 0 );
	float far = DEVO_SSR_FAR( here.a );
	here.a = DEVO_SSR_TRUST( here.a );
	// (the second pass hands on the plain trust, the first one keeps both for it)
	bool second = push.params.y > 0.5;
	float k = inv_depth( p );
	if ( k <= 0.0 ) {
		out_color = vec4( here.rgb, second ? here.a : DEVO_SSR_PACK( here.a, far ) );
		return;
	}
	// between samples, in this image's pixels - so the blur follows r_devoRTQuality: more
	// rays, smaller pixels, a sharper reflection; fewer rays, a softer one
	float spacing = clamp( far * 9.0, 0.3, 2.5 );
	// (fullrender, push.up.w 1: half as wide, the reflections come out crisper)
	if ( push.up.w > 0.5 )
		spacing *= 0.5;

	// how 1 / depth changes per pixel, from the side that lies on the same surface
	float up = inv_depth( min( p + axis, last ) ) - k;
	float down = k - inv_depth( max( p - axis, ivec2( 0 ) ) );
	float slope = abs( up ) < abs( down ) ? up : down;

	vec4 sum = here;
	float weights = 1.0, fars = far;
	for ( int i = -4; i <= 4; i++ ) {
		if ( i == 0 )
			continue;
		int at = int( round( float( i ) * spacing ) );
		ivec2 q = p + axis * at;
		if ( any( lessThan( q, ivec2( 0 ) ) ) || any( greaterThan( q, last ) ) )
			continue;
		float expected = k + slope * float( at );
		if ( expected <= 0.0 )
			continue;
		float off = abs( inv_depth( q ) / expected - 1.0 );
		float w = exp( -float( i * i ) * 0.1 ) * max( 1.0 - off * 30.0, 0.0 );
		vec4 c = texelFetch( reflect_texture, q, 0 );
		sum += vec4( c.rgb, DEVO_SSR_TRUST( c.a ) ) * w;
		fars += DEVO_SSR_FAR( c.a ) * w;
		weights += w;
	}
	sum /= weights;
	out_color = vec4( sum.rgb, second ? sum.a : DEVO_SSR_PACK( sum.a, fars / weights ) );
}
