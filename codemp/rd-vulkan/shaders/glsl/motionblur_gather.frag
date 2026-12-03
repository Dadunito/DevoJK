#version 450
#extension GL_GOOGLE_include_directive : require

#include "global.h"

/*
Motion blur, pass 4: the reconstruction filter (McGuire, Hennessy, Bukowski, Osman 2012).
Each pixel takes params.w samples along the longest motion around it. A sample counts
where its own motion reaches this pixel (it is in front, or blurred over it), where this
pixel's motion reaches it (this pixel is in front), and where both blur into each other.
*/

layout(set = 0, binding = 0) uniform sampler2D color_texture;
layout(set = 1, binding = 0) uniform sampler2D velocity_texture;
layout(set = 2, binding = 0) uniform sampler2D neighbor_texture;
layout(set = 3, binding = 0) uniform sampler2D depth_texture;	// eye depth, 0 = sky

layout(location = 0) in vec2 frag_tex_coord;
layout(location = 0) out vec4 out_color;

layout(push_constant) uniform MotionBlurParams {
	vkMotionBlur_t push;
};

float eyeDepth( ivec2 p )
{
	float d = texelFetch( depth_texture, p, 0 ).r;
	return d > 0.0 ? d : 1e6;
}

float cone( float dist, float len )
{
	return clamp( 1.0 - dist / len, 0.0, 1.0 );
}

float cylinder( float dist, float len )
{
	return 1.0 - smoothstep( 0.95 * len, 1.05 * len, dist );
}

// 1 where depth a lies in front of depth b, fading over a few units
float inFront( float a, float b )
{
	float extent = max( 4.0, 0.02 * min( a, b ) );
	return clamp( 1.0 - ( a - b ) / extent, 0.0, 1.0 );
}

void main()
{
	ivec2 X = ivec2( gl_FragCoord.xy );
	ivec2 size = textureSize( velocity_texture, 0 );
	int k = int( push.params.z );

	vec4 cX = texelFetch( color_texture, X, 0 );
	vec2 vn = texelFetch( neighbor_texture, X / k, 0 ).rg;
	float lenN = length( vn );

	// nothing around here moves more than half a pixel
	if ( lenN <= 0.5 ) {
		out_color = cX;
		return;
	}

	vec2 vX = texelFetch( velocity_texture, X, 0 ).rg;
	float lenX = max( length( vX ), 0.5 );
	float zX = eyeDepth( X );

	float weight = 1.0 / lenX;
	vec3 sum = cX.rgb * weight;

	// a different start per pixel, so the samples' steps don't show as bands
	float jitter = fract( 52.9829189 * fract( dot( gl_FragCoord.xy, vec2( 0.06711056, 0.00583715 ) ) ) ) - 0.5;
	int samples = int( push.params.w );

	for ( int i = 0; i < samples; i++ ) {
		float t = mix( -1.0, 1.0, ( float( i ) + jitter + 1.0 ) / float( samples + 1 ) );
		ivec2 Y = clamp( ivec2( gl_FragCoord.xy + vn * t ), ivec2( 0 ), size - 1 );
		if ( Y == X )
			continue;

		float dist = lenN * abs( t );
		float zY = eyeDepth( Y );
		float lenY = max( length( texelFetch( velocity_texture, Y, 0 ).rg ), 0.5 );

		float f = inFront( zY, zX );	// the sample is in front of this pixel
		float b = inFront( zX, zY );	// this pixel is in front of the sample

		float a = f * cone( dist, lenY ) + b * cone( dist, lenX )
			+ cylinder( dist, lenY ) * cylinder( dist, lenX ) * 2.0;

		sum += texelFetch( color_texture, Y, 0 ).rgb * a;
		weight += a;
	}

	out_color = vec4( sum / weight, cX.a );
}
