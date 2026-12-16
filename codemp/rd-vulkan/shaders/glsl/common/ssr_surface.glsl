// DevoJK reflections: a spot of the picture, seen from the eye, worked out from the depth
// alone - for the rays (ssr_rays.frag).
// Needs depth_texture and push (vkSSR_t) declared before it.

// where a full-size depth pixel lies, seen from the eye
vec3 eye_position( ivec2 texel, float d, vec2 size )
{
	vec2 ndc = ( vec2( texel ) + 0.5 ) / size * 2.0 - 1.0;
	return vec3( d * push.eye.x * ndc.x + push.eye.y, d * push.eye.z * ndc.y, -d );
}

// the step to the neighbour on one axis, from the side that lies on the same surface (the
// nearer in depth): across a ledge's edge the other side gives a wrong direction
vec3 surface_step( ivec2 texel, ivec2 axis, vec3 here, vec2 size )
{
	ivec2 last = ivec2( size ) - 1;
	ivec2 a = clamp( texel + axis, ivec2( 0 ), last );
	ivec2 b = clamp( texel - axis, ivec2( 0 ), last );
	float da = texelFetch( depth_texture, a, 0 ).r;
	float db = texelFetch( depth_texture, b, 0 ).r;
	// (the sky and a neighbour clamped back onto this pixel don't count)
	float ea = da > 0.0 && a != texel ? abs( da + here.z ) : 1e30;
	float eb = db > 0.0 && b != texel ? abs( db + here.z ) : 1e30;
	if ( min( ea, eb ) > 1e29 )
		return vec3( 0.0 );
	return ea < eb ? eye_position( a, da, size ) - here : here - eye_position( b, db, size );
}
