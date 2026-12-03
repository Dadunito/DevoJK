#version 450
#extension GL_GOOGLE_include_directive : require

#include "global.h"

/*
Motion blur, pass 1: how far each pixel moved on screen since the previous frame, in
pixels. The spot is put back into the world from its depth, and the previous frame's
camera projects it again: that is the camera's share. A spot inside one of the moving
models' spheres is also moved back by that model's own motion, which is the model's share.
Both shares have their own strength, and the player's own model has a third one.
*/

layout(set = 0, binding = 0) uniform sampler2D depth_texture;	// eye depth, 0 = sky

layout(set = 1, binding = 0) readonly buffer MotionBlurModels {
	vec4 sphere[MB_MAX_SPHERES];	// eye-space centre, radius
	vec4 move[MB_MAX_SPHERES];		// eye-space motion, w: 1 = the player's own model
} models;

layout(location = 0) in vec2 frag_tex_coord;
layout(location = 0) out vec2 out_velocity;

layout(push_constant) uniform MotionBlurParams {
	vkMotionBlur_t push;
};

vec2 previous_ndc( vec4 eye, out bool ok )
{
	float pw = dot( push.prev_w, eye );
	ok = pw > 1e-4;
	return ok ? vec2( dot( push.prev_x, eye ), dot( push.prev_y, eye ) ) / pw : vec2( 0.0 );
}

void main()
{
	ivec2 pixel = ivec2( gl_FragCoord.xy );
	vec2 size = vec2( textureSize( depth_texture, 0 ) );
	float d = texelFetch( depth_texture, pixel, 0 ).r;
	vec2 ndc = ( gl_FragCoord.xy / size ) * 2.0 - 1.0;

	float ax = push.eye.x;
	float cx = push.eye.y;
	float ay = push.eye.z;

	vec4 eye;
	int hit = -1;
	if ( d <= 0.0 ) {
		// the sky: a direction, it moves only with the camera's turning
		eye = vec4( ax * ndc.x, ay * ndc.y, -1.0, 0.0 );
	} else {
		// the first-person weapon (drawn at a squeezed depth) stays sharp
		if ( d < 12.0 ) {
			out_velocity = vec2( 0.0 );
			return;
		}
		eye = vec4( d * ax * ndc.x + cx, d * ay * ndc.y, -d, 1.0 );

		// the nearest sphere the spot lies in
		int count = int( push.eye.w );
		float best = 1e30;
		for ( int i = 0; i < count; i++ ) {
			vec3 o = eye.xyz - models.sphere[i].xyz;
			float r = models.sphere[i].w;
			float q = dot( o, o );
			if ( q < r * r && q < best ) {
				best = q;
				hit = i;
			}
		}
	}

	bool ok;
	vec2 prevStill = previous_ndc( eye, ok );
	if ( !ok ) {
		out_velocity = vec2( 0.0 );
		return;
	}
	vec2 camera = ndc - prevStill;
	vec2 v;

	if ( hit < 0 ) {
		v = camera * push.strength.x;
	} else {
		bool okMoved;
		vec2 prevMoved = previous_ndc( vec4( eye.xyz - models.move[hit].xyz, 1.0 ), okMoved );
		vec2 full = okMoved ? ndc - prevMoved : camera;
		if ( models.move[hit].w > 0.5 )
			v = full * push.strength.z;									// the player's own model
		else
			v = camera * push.strength.x + ( full - camera ) * push.strength.y;	// another character
	}

	v *= 0.5 * size * push.params.y;

	// no longer than a tile: the gather looks only that far
	float len = length( v );
	if ( len > push.params.z )
		v *= push.params.z / len;

	out_velocity = v;
}
