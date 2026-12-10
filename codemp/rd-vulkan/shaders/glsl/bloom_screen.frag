#version 450

/*
DevoJK bloom blend: a glow like sunlit sand in the desert - the colour of what it comes
from, never white, with a fine, confident edge.

 - Never white: added as "screen" (B + D * (1 - B)), so the glow fills only the room that
   is left below white. A dark spot next to bright sand gets the whole glow; a wall already
   near white gets almost nothing and keeps its texture. Nothing can go past white.
 - Its own colour: the glow keeps the hue of its source and is a little more saturated,
   so sand glows warm, sky blue - it never fades to grey-white.
 - A fine edge: the narrow blur levels weigh most, the wide ones less: a crisp halo
   rather than a fog over the whole picture.

Needs dual-source blending: the picture underneath is multiplied by 1 - out_keep.
*/

layout(set = 0, binding = 0) uniform sampler2D texture0;
layout(set = 1, binding = 0) uniform sampler2D texture1;
layout(set = 2, binding = 0) uniform sampler2D texture2;
layout(set = 3, binding = 0) uniform sampler2D texture3;

layout(location = 0) in vec2 tex_coord;

layout(location = 0, index = 0) out vec4 out_color;
layout(location = 0, index = 1) out vec4 out_keep;

layout(constant_id = 1) const float obScale = 2.0;
layout(constant_id = 4) const float factor = 0.5;

void main()
{
	// narrow levels first: they make the edge
	vec3 base = texture(texture0, tex_coord).rgb * 1.6
			  + texture(texture1, tex_coord).rgb * 1.0
			  + texture(texture2, tex_coord).rgb * 0.6
			  + texture(texture3, tex_coord).rgb * 0.35;

	if ( dot(base,base) == 0.0 )
	{
		discard;
	}

	// the glow's own colour, a little more saturated (never towards grey or white)
	const vec3 luma = vec3( 0.2126, 0.7152, 0.0722 );
	float l = dot( base, luma );
	base = max( mix( vec3( l ), base, 1.35 ), vec3( 0.0 ) );

	// the glow as it shows on screen (the picture is shown times obScale), screen-blended
	vec3 B = min( base * factor * obScale, vec3( 0.95 ) );
	out_color = vec4( B / obScale, 0.0 );
	out_keep = vec4( B, 1.0 );
}
