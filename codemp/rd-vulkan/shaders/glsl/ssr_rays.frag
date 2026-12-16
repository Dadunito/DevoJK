#version 450
#extension GL_GOOGLE_include_directive : require

#include "global.h"

/*
DevoJK: ray-traced reflections, the trace (when r_devoRT is on; see tr_devo_rt.cpp and
vk_ssr_capture).

Drawn at a part of the screen's size (r_devoRTQuality, half by default): for every pixel the surface's place and direction are
worked out from the depth, as in the screen-space trace, and the reflected ray is shot
into the map's own triangles. So it finds what it reflects wherever that is, on the
screen or not.

What a ray sees where it hits: the surface's texture as its average colour, lit by the
full bake through the light atlas, or by its corners' colours, and its own glow (see
tr_devo_rt.cpp). Players and NPCs, which move, are tested as well, as standing capsules
in a plain lit grey. Where the hit is in the picture and nothing stands in front of it, the
picture itself is better - every detail of the texture, the real light, players - so it
is taken from there, fading into the ray's own colour towards the screen's edges and
wherever the hit is hidden. The surfaces then read the result as they read the
reflections' usual result (colour times trust, see DEVO_SSR_PACK); a ray that hits nothing (the
sky, the far distance) leaves the surface to its cubemap.

Test views (push.params.x, from r_devoRTView): 1 = how far each ray went, 2 = how many
boxes and triangles it looked at - the cost, 3 = what the rays alone see.

The push block's prev_x/y/w hold, for this pass only, the way from eye space into the
world: rows of a 3x4 matrix (the history pass gets its own values back).
*/

layout(set = 0, binding = 0) uniform sampler2D depth_texture;	// eye depth, 0 = sky
layout(set = 1, binding = 0) uniform sampler2D picture_texture;	// the picture, shrunk (see picture_level)

// the map's tree of boxes (see rtNode in tr_devo_rt.cpp): corners, and in w either the
// first of two children (count 0) or the first triangle and how many
layout(std430, set = 3, binding = 0) readonly buffer RTNodes {
	vec4 rt_nodes[];
};
// its triangles (rtTri): a corner, and the two edges from it
layout(std430, set = 3, binding = 1) readonly buffer RTTris {
	vec4 rt_tris[];
};
// how each triangle looks (rtShade, five vec4s): its corners in the light atlas, how it is
// lit, its texture's average colour, its corners' light, the light it gives off
layout(std430, set = 3, binding = 2) readonly buffer RTShades {
	vec4 rt_shades[];
};
// the full bake's light, the pages side by side
layout(set = 4, binding = 0) uniform sampler2D rt_light;
// this frame's players and NPCs (vk_devo_rt_models): how many, then for each a standing
// capsule - its line's bottom and radius, its top - and the colour it shows
layout(std430, set = 5, binding = 0) readonly buffer RTModels {
	vec4 modelCount;
	vec4 models[];
};

layout(location = 0) in vec2 frag_tex_coord;
layout(location = 0) out vec4 out_color;

layout(push_constant) uniform SSRParams {
	vkSSR_t push;
};

#include "common/ssr_surface.glsl"

// the picture's sizes, packed (see SSR_ShrinkPicture): 1 = the largest on top, 2 and 3 =
// a half and a quarter of it side by side below
vec3 picture_level( vec2 uv, int level )
{
	float f = push.eye.w;
	vec2 off = vec2( 0.0 ), scale = vec2( 1.0, f );
	if ( level == 2 ) {
		off = vec2( 0.0, f );
		scale = vec2( 0.5, 1.0 - f );
	} else if ( level >= 3 ) {
		off = vec2( 0.5, f );
		scale = vec2( 0.25, ( 1.0 - f ) * 0.5 );
	}
	vec2 inset = 1.0 / ( vec2( textureSize( picture_texture, 0 ) ) * scale );
	return textureLod( picture_texture, off + clamp( uv, inset, 1.0 - inset ) * scale, 0.0 ).rgb;
}

// (fullrender, push.up.w 1: four times the reach and the boxes, for one picture the time
// doesn't matter)
#define RAY_FAR		( push.up.w > 0.5 ? 16384.0 : 4096.0 )
#define MAX_VISITS	( push.up.w > 0.5 ? 1536 : 384 )	// boxes looked into before a ray gives up (the cost's cap)

#include "common/rt_trace.glsl"

// where the ray first meets a capsule (the line a-b, radius r), or -1
float capsule( vec3 o, vec3 d, vec3 a, vec3 b, float r )
{
	vec3 ba = b - a, oa = o - a;
	float baba = dot( ba, ba ), bard = dot( ba, d ), baoa = dot( ba, oa );
	float rdoa = dot( d, oa ), oaoa = dot( oa, oa );
	float qa = baba - bard * bard;
	float qb = baba * rdoa - baoa * bard;
	float qc = baba * oaoa - baoa * baoa - r * r * baba;
	float h = qb * qb - qa * qc;
	if ( h >= 0.0 && qa > 1e-6 ) {
		float t = ( -qb - sqrt( h ) ) / qa;
		float y = baoa + t * bard;
		if ( y > 0.0 && y < baba )
			return t;
		// the round ends
		vec3 oc = y <= 0.0 ? oa : o - b;
		qb = dot( d, oc );
		qc = dot( oc, oc ) - r * r;
		h = qb * qb - qc;
		if ( h > 0.0 )
			return -qb - sqrt( h );
	}
	return -1.0;
}

// a colour for a number from 0 to 1: blue, green, yellow, red
vec3 heat( float x )
{
	x = clamp( x, 0.0, 1.0 );
	return clamp( vec3( 1.5 - abs( 4.0 * x - 3.0 ), 1.5 - abs( 4.0 * x - 2.0 ), 1.5 - abs( 4.0 * x - 1.0 ) ), 0.0, 1.0 );
}

void main()
{
	out_color = vec4( 0.0, 0.0, 0.0, DEVO_SSR_PACK( 0.0, 1.0 ) );

	ivec2 isize = textureSize( depth_texture, 0 );
	vec2 size = vec2( isize );
	// (the depth pixel at this pixel's place times the sizes' ratio, see r_devoRTQuality)
	// (the picture's image is taller than the reflections - the smaller sizes sit under the
	// largest - so its width alone gives the ratio, the same both ways)
	vec2 ratio = vec2( size.x / float( textureSize( picture_texture, 0 ).x ) );
	ivec2 texel = min( ivec2( vec2( ivec2( gl_FragCoord.xy ) ) * ratio ), isize - 1 );
	float depth = texelFetch( depth_texture, texel, 0 ).r;
	if ( depth < 12.0 )
		return;

	vec3 P = eye_position( texel, depth, size );
	vec3 N = cross( surface_step( texel, ivec2( 2, 0 ), P, size ), surface_step( texel, ivec2( 0, 2 ), P, size ) );
	float len = length( N );
	if ( !( len > 1e-6 ) )
		return;
	N /= len;
	if ( dot( N, P ) > 0.0 )
		N = -N;
	vec3 R = reflect( normalize( P ), N );
	P += N * max( 0.5, depth * 0.002 );	// (off the surface, or the ray meets the surface itself)

	// into the world
	vec3 o = vec3( dot( push.prev_x.xyz, P ) + push.prev_x.w,
	               dot( push.prev_y.xyz, P ) + push.prev_y.w,
	               dot( push.prev_w.xyz, P ) + push.prev_w.w );
	vec3 d = normalize( vec3( dot( push.prev_x.xyz, R ), dot( push.prev_y.xyz, R ), dot( push.prev_w.xyz, R ) ) );

	int visits, tri;
	vec2 bary;
	float t = trace( o, d, visits, tri, bary );

	// a player or NPC nearer than the map's own hit
	int model = -1;
	int numModels = int( modelCount.x );
	for ( int i = 0; i < numModels; i++ ) {
		float tm = capsule( o, d, models[i * 3].xyz, models[i * 3 + 1].xyz, models[i * 3].w );
		if ( tm > 0.0 && tm < t ) {
			t = tm;
			model = i;
		}
	}
	bool hit = model >= 0 || tri >= 0;

	// what the ray sees there
	vec3 seen = vec3( 0.0 );
	if ( model >= 0 ) {
		seen = models[model * 3 + 2].rgb;
	} else if ( tri >= 0 ) {
		seen = rt_seen( tri, bary );
	}

	if ( push.params.x < 0.5 ) {
		if ( !hit )
			return;		// (nothing hit: the cubemap, see gen_frag)
		// how far behind the mirror it is, compared to the way from the eye (the blur's
		// width, see ssr_blur.frag)
		float far = t / ( t + length( P ) );
		// (fullrender: always the sharpest picture; the blur pass still softens far ones)
		float lod = push.up.w > 0.5 ? 0.0 : clamp( far * 8.0, 0.0, 2.0 );

		// the hit in the picture: on the screen, in front of the eye, and the picture's depth
		// there is the hit's own (not something standing in front of it)
		vec3 H = P + R * t;
		vec3 colour = seen;
		if ( H.z < -2.0 ) {
			vec2 uv = vec2( ( H.x - push.eye.y ) / push.eye.x, H.y / push.eye.z ) / -H.z * 0.5 + 0.5;
			vec2 edge = min( uv, 1.0 - uv );
			float onScreen = smoothstep( 0.0, 0.08, edge.x ) * smoothstep( 0.0, 0.08, edge.y );
			if ( onScreen > 0.0 ) {
				float scene = textureLod( depth_texture, uv, 0.0 ).r;
				float gap = abs( scene + H.z );
				float seenThere = scene > 0.0 ? 1.0 - smoothstep( 0.0, max( 8.0, -H.z * 0.03 ), gap - max( 4.0, -H.z * 0.01 ) ) : 0.0;
				vec3 picture = lod < 1.0 ? mix( picture_level( uv, 1 ), picture_level( uv, 2 ), lod )
					: mix( picture_level( uv, 2 ), picture_level( uv, 3 ), lod - 1.0 );
				colour = mix( seen, picture, onScreen * seenThere );
			}
		}
		// The deeper the reflected thing lies "inside the floor" (far: 0 at the surface, 0.5
		// when it is as far behind the mirror as the eye is in front), the fainter, down to
		// a little over half: a real floor's dust and wear swallow the far part of what it
		// mirrors, while what stands on it reflects fully. Only the strength fades; the
		// sharpness stays as it is. (In play and in fullrender alike.)
		colour *= 1.0 - 0.45 * smoothstep( 0.05, 0.6, far );
		// (no brighter than 8 times white, as the screen trace: one lamp pixel must not
		// outshine a whole blur)
		out_color = vec4( min( colour, vec3( 8.0 ) ), DEVO_SSR_PACK( 1.0, far ) );
	} else if ( push.params.x > 2.5 ) {
		out_color = vec4( seen, 1.0 );
	} else if ( push.params.x > 1.5 ) {
		out_color = vec4( heat( float( visits ) / 128.0 ), 1.0 );
	} else if ( push.params.x > 0.5 ) {
		// near: blue, then green and yellow, far: red; nothing hit: black
		out_color = vec4( t < RAY_FAR ? heat( sqrt( t / RAY_FAR ) ) : vec3( 0.0 ), 1.0 );
	}
}
