#version 450
#extension GL_GOOGLE_include_directive : require

#include "global.h"

/*
DevoJK: screen-space reflections, pass 3 - this frame's reflections blended into those of
the frames before.

A ray that just misses a thin lamp in one frame and meets it in the next makes the
reflection flicker as the camera moves. Here every spot is put back into the world from its
depth and looked up where it was on the last frame's screen, and only a small part of the
new frame is mixed into what was there: single hits and misses even out. The trace starts
its steps elsewhere each frame, so together the frames also see finer than one alone.

What the last frames held is first pulled into the range of colours found around the spot
now. That drops what is no longer true - a player walked by, a door opened, the spot was
hidden a moment ago - so nothing leaves a trail.
*/

layout(set = 0, binding = 0) uniform sampler2D depth_texture;		// eye depth, 0 = sky
layout(set = 1, binding = 0) uniform sampler2D reflect_texture;		// this frame's, blurred
layout(set = 2, binding = 0) uniform sampler2D history_texture;		// the frames before

layout(location = 0) in vec2 frag_tex_coord;
layout(location = 0) out vec4 out_color;

layout(push_constant) uniform SSRParams {
	vkSSR_t push;
};

void main()
{
	ivec2 p = ivec2( gl_FragCoord.xy );
	ivec2 last = textureSize( reflect_texture, 0 ) - 1;
	vec4 now = texelFetch( reflect_texture, p, 0 );
	out_color = now;

	// (params.w = this frame's share; 1 = nothing usable from before: a new map, a teleport)
	if ( push.params.w >= 1.0 )
		return;

	ivec2 isize = textureSize( depth_texture, 0 );
	vec2 ratio = vec2( isize ) / vec2( last + 1 );	// (the sizes' ratio, see r_devoRTQuality)
	ivec2 texel = min( ivec2( vec2( p ) * ratio ), isize - 1 );
	float d = texelFetch( depth_texture, texel, 0 ).r;
	if ( d <= 0.0 )
		return;
	vec2 size = vec2( isize );
	vec2 ndc = ( vec2( texel ) + 0.5 ) / size * 2.0 - 1.0;
	vec4 eye = vec4( d * push.eye.x * ndc.x + push.eye.y, d * push.eye.z * ndc.y, -d, 1.0 );
	float w = dot( push.prev_w, eye );
	if ( w <= 1.0 )
		return;
	vec2 uv = vec2( dot( push.prev_x, eye ), dot( push.prev_y, eye ) ) / w * 0.5 + 0.5;
	if ( any( lessThan( uv, vec2( 0.0 ) ) ) || any( greaterThan( uv, vec2( 1.0 ) ) ) )
		return;
	// (a reflection pixel stands for the full-size one at its corner, not for its middle:
	// that much off each frame would make the reflection creep)
	uv += ( 0.5 * ratio - 0.5 ) / size;

	// the colours around the spot now: their average and how much they vary
	vec4 sum = now, squares = now * now;
	for ( int i = 0; i < 8; i++ ) {
		int k = i < 4 ? i : i + 1;	// (the 3x3 without its middle)
		vec4 c = texelFetch( reflect_texture, clamp( p + ivec2( k % 3 - 1, k / 3 - 1 ) * 3, ivec2( 0 ), last ), 0 );
		sum += c;
		squares += c * c;
	}
	vec4 mean = sum / 9.0;
	vec4 range = sqrt( max( squares / 9.0 - mean * mean, vec4( 0.0 ) ) ) * 1.5 + mean * 0.1 + 0.002;

	vec4 before = clamp( textureLod( history_texture, uv, 0.0 ), mean - range, mean + range );
	out_color = mix( before, now, push.params.w );
}
