#ifndef SHADER_PBR_GLSL
#define SHADER_PBR_GLSL

#if defined(PER_PIXEL_LIGHTING)
	float WrapLambert( in float NL, in float w )
	{
		return clamp((NL + w) / pow(1.0 + w, 2.0), 0.0, 1.0);
	}

	vec3 Diffuse_Lambert(in vec3 DiffuseColor)
	{
		return DiffuseColor * (1.0 / M_PI);
	}

	/*
	DevoJK parallax occlusion mapping. The height map is the alpha of a normalHeightMap
	(_nh) texture - after the image's swizzle the normal texture's red channel - with
	white the top and black the deepest point; a plain normal map (_n, or no alpha) is
	all white: flat, no shift. The view ray is walked down into the surface in steps
	until it is below the height field, then the last two steps are blended. 'depth' is
	how deep black is, in texture coordinates (r_baseParallax, or the stage's own).
	*/
	/*
	DevoJK relief: a surface with a height map (the alpha of a _nh texture, see
	DevoParallax) shades its own bumps. gen_frag fills these in (devoHeightOn) once it
	knows the surface; every light that reaches the spot - the live lamps and sun, and
	the baked lamps turned to the normal map - asks DevoHeightShadow how much of it the
	height field itself keeps off: from the spot, a few steps towards the light through
	the height field, and where a bump rises above that path the light is (softly) cut.
	*/
	bool  devoHeightOn = false;
	vec2  devoHeightUV, devoHeightDx, devoHeightDy;
	vec3  devoHeightT, devoHeightB, devoHeightN;
	float devoHeightDepth = 0.0;

	float DevoHeightShadow( in vec3 L )
	{
		if ( !devoHeightOn )
			return 1.0;
		vec3 lt = vec3( dot( L, devoHeightT ), dot( L, devoHeightB ), dot( L, devoHeightN ) );
		if ( lt.z <= 0.02 )
			return 1.0;		// (the light is behind the surface: NL already says so)
		vec2 dx = devoHeightDx, dy = devoHeightDy;	// (taken once, outside the light loop)
		float h0 = textureGrad( normal_texture, devoHeightUV, dx, dy ).r;
		// up to the top of the height field, in 8 steps
		const int STEPS = 8;
		float rise = ( 1.0 - h0 ) / float( STEPS );
		vec2 stepUV = lt.xy / lt.z * devoHeightDepth * rise;
		float blocked = 0.0;
		vec2 uv = devoHeightUV;
		float rayH = h0;
		for ( int i = 1; i <= STEPS; i++ ) {
			uv += stepUV;
			rayH += rise;
			float h = textureGrad( normal_texture, uv, dx, dy ).r;
			// how far the bump rises above the path, closer bumps counting more
			blocked = max( blocked, ( h - rayH ) * 6.0 * ( 1.0 - float( i - 1 ) / float( STEPS ) ) );
		}
		float vis = 1.0 - clamp( blocked, 0.0, 1.0 ) * 0.85;
		return isnan( vis ) ? 1.0 : vis;
	}

	vec2 DevoParallax( in vec2 uv, in vec3 vertexNormal, in vec4 vertexTangent, in vec3 viewDir, in float depth )
	{
		// (a broken tangent - not a number, as some odd polygons get - must not reach the
		// texture position: every lookup after it read nonsense, and the surface showed one
		// flat colour, or black once the live light used it too - ffa4's sunken floor)
		if ( any( isnan( vertexTangent ) ) || any( isnan( vertexNormal ) ) || any( isnan( viewDir ) ) )
			return uv;
		if ( dot( vertexNormal, vertexNormal ) < 1e-12 || dot( vertexTangent.xyz, vertexTangent.xyz ) < 1e-12 )
			return uv;
		vec3 n = normalize( vertexNormal );
		vec3 t = vertexTangent.xyz - n * dot( n, vertexTangent.xyz );
		if ( dot( t, t ) < 1e-12 )
			return uv;
		t = normalize( t );
		vec3 b = vertexTangent.w * cross( n, t );
		vec3 v = normalize( viewDir );
		vec3 vt = vec3( dot( v, t ), dot( v, b ), dot( v, n ) );
		if ( vt.z < 0.08 )
			return uv;		// grazing views: leave it flat rather than smear it

		// more steps at shallow angles, where the ray travels further across the texture
		float steps = mix( 24.0, 8.0, clamp( vt.z, 0.0, 1.0 ) );
		float layer = 1.0 / steps;
		vec2 stepUV = -vt.xy / vt.z * depth * layer;
		vec2 dx = dFdx( uv ), dy = dFdy( uv );

		vec2 cur = uv;
		float rayDepth = 0.0;
		float surfDepth = 1.0 - textureGrad( normal_texture, cur, dx, dy ).r;
		for ( int i = 0; i < 32 && rayDepth < surfDepth; i++ ) {
			if ( float( i ) >= steps )
				break;
			cur += stepUV;
			rayDepth += layer;
			surfDepth = 1.0 - textureGrad( normal_texture, cur, dx, dy ).r;
		}
		// between the last step above the surface and the first below it
		vec2 prev = cur - stepUV;
		float after = surfDepth - rayDepth;
		float before = ( 1.0 - textureGrad( normal_texture, prev, dx, dy ).r ) - ( rayDepth - layer );
		float w = after / ( after - before + 1e-5 );
		vec2 result = mix( cur, prev, clamp( w, 0.0, 1.0 ) );
		return any( isnan( result ) ) || any( isinf( result ) ) ? uv : result;
	}

	vec3 CalcNormal( in vec3 vertexNormal, in vec4 vertexTangent, in vec2 frag_tex_coord )
	{
		if ( normal_texture_set > -1 ) {
			vec3 biTangent = vertexTangent.w * cross(vertexNormal, vertexTangent.xyz);
			vec3 n = texture(normal_texture, frag_tex_coord).agb - vec3(0.5);

			n.xy *= u_global.normalScale.xy * 1.2;	// (a fifth stronger: the relief reads better)
			n.z = sqrt(clamp((0.25 - n.x * n.x) - n.y * n.y, 0.0, 1.0));
			n = n.x * vertexTangent.xyz + n.y * biTangent + n.z * vertexNormal;

			// DevoJK: degenerate geometry (zero-length normal or tangent) must not give a
			// NaN normal, which draws the surface black: fall back to the vertex normal
			if ( dot( n, n ) > 1e-12 )
				return normalize(n);
		}

		if ( dot( vertexNormal, vertexNormal ) > 1e-12 )
			return normalize(vertexNormal);
		return vec3( 0.0, 0.0, 1.0 );
	}

	vec3 CalcDiffuse( in vec3 diffuse, in float NE, in float NL,
		in float LH, in float roughness )
	{
		return Diffuse_Lambert(diffuse);
	}

	vec3 F_Schlick( in vec3 SpecularColor, in float VH )
	{
		float Fc = pow(1 - VH, 5);
		return clamp(50.0 * SpecularColor.g, 0.0, 1.0) * Fc + (1 - Fc) * SpecularColor; //hacky way to decide if reflectivity is too low (< 2%)
	}

	float D_GGX( in float NH, in float a )
	{
		float a2 = a * a;
		float d = (NH * a2 - NH) * NH + 1;
		return a2 / (M_PI * d * d);
	}

	// Appoximation of joint Smith term for GGX
	// [Heitz 2014, "Understanding the Masking-Shadowing Function in Microfacet-Based BRDFs"]
	float V_SmithJointApprox( in float a, in float NV, in float NL )
	{
		float Vis_SmithV = NL * (NV * (1 - a) + a);
		float Vis_SmithL = NV * (NL * (1 - a) + a);
		return 0.5 * (1.0 / (Vis_SmithV + Vis_SmithL));
	}

	vec3 CalcSpecular( in vec3 specular, in float NH, in float NL,
		in float NE, float LH, in float VH, in float roughness )
	{
		vec3  F = F_Schlick(specular, VH);
		float D = D_GGX(NH, roughness);
		float V = V_SmithJointApprox(roughness, NE, NL);

		return D * F * V;
	}

	vec3 CalcIBLContribution( in float roughness, in vec3 N, in vec3 E,
		in float NE, in vec3 specular )
	{
		vec3 R = reflect(-E, N);
		R.y *= -1.0f;
	
		vec3 cubeLightColor = textureLod(env_texture, R, roughness * 6).rgb * 1.0;
		vec2 EnvBRDF = texture(brdflut_texture, vec2(NE, 1.0 - roughness)).rg;

		return cubeLightColor * (specular.rgb * EnvBRDF.x + EnvBRDF.y);
	}

	#ifdef VK_DLIGHT_GPU
		float CalcLightAttenuation(float normDist)
		{
			// zero light at 1.0, approximating q3 style
			float attenuation = 0.5 * normDist - 0.5;
			return clamp(attenuation, 0.0, 1.0);
		}

		// DevoGI: the same light a lamp gave this spot in the bake:
		// strength * cos(at the lamp) / distance^2, softened right at the lamp by its
		// area and faded out smoothly before the lamp's reach
		float CalcDevoLampAttenuation( in vkUniformLightEntry_t light, in vec3 L, in float sqrLightDist, in float radiusSqr )
		{
			float cosE = 1.0;
			// origin.w = type + 10 * ( mask channel + 1 ): type 1 is a glowing surface
			float type = mod( light.origin.w, 10.0 );
			if ( type < 1.5 || ( type > 3.5 && type < 4.5 ) ) {
				cosE = -dot( light.normal.xyz, L );
				// behind the glowing surface - or on it: a lamp must not light its own face,
				// where the angle is a hair either side of flat and the light flickered
				if ( cosE * sqrt( sqrLightDist ) < 1.5 )
					return 0.0;
			}
			float fade = 1.0 - ( sqrLightDist * sqrLightDist ) / ( radiusSqr * radiusSqr );
			return cosE * fade * fade / ( sqrLightDist + light.normal.w );
		}

		/*
		DevoGI: a glowing rectangle (a light strip, a panel) lights a spot by its whole
		area - the exact form factor of the rectangle seen from the spot, as the bake
		lights it (gi_rect_form_factor) - not from one point in its middle: a long strip
		right under a ceiling lit it in a few round spots. L comes back as the direction to
		the rectangle's point nearest the spot (for the highlights and the shadows), and the
		result is scaled so that, times dot( N, L ), it gives the rectangle's light.
		*/
		float DevoRectLight( in vkUniformLightEntry_t light, in vec3 position, in vec3 N, in float sqrLightDist, in float radiusSqr, inout vec3 L )
		{
			vec3 n = light.normal.xyz;
			vec3 u = light.axis.xyz;
			float halfU = length( u );
			vec3 uDir = u / max( halfU, 1e-4 );
			vec3 v = normalize( cross( n, uDir ) ) * light.axis.w;
			vec3 c = light.origin.xyz;
			// in front of the glowing face only
			if ( dot( position - c, n ) < 0.5 )
				return 0.0;
			vec3 corner[4];
			corner[0] = c - u - v;
			corner[1] = c + u - v;
			corner[2] = c + u + v;
			corner[3] = c - u + v;
			float F = 0.0;
			for ( int k = 0; k < 4; k++ ) {
				vec3 a = normalize( corner[k] - position );
				vec3 b = normalize( corner[( k + 1 ) & 3] - position );
				float cosAB = clamp( dot( a, b ), -1.0, 1.0 );
				vec3 g = cross( a, b );
				float gl = length( g );
				if ( gl > 1e-6 )
					F += acos( cosAB ) * dot( g / gl, N );
			}
			F = abs( F ) * ( 1.0 / 6.2831853 );
			// the nearest point of the rectangle: the direction of the light
			vec3 d = position - c;
			vec3 nearest = c + uDir * clamp( dot( d, uDir ), -halfU, halfU )
				+ normalize( v ) * clamp( dot( d, normalize( v ) ), -light.axis.w, light.axis.w );
			vec3 toL = nearest - position;
			float dl = length( toL );
			L = dl > 1e-4 ? toL / dl : n;
			float NL = max( dot( N, L ), 0.05 );
			float area = 4.0 * halfU * light.axis.w;
			float fade = 1.0 - ( sqrLightDist * sqrLightDist ) / ( radiusSqr * radiusSqr );
			// (the lamp's colour holds its strength as the bake counts it: photons over its
			// area, times pi times the form factor - see gi_direct_point)
			float irr = 3.14159265 * F / max( area, 1.0 ) * fade * fade;
			return isnan( irr ) ? 0.0 : irr / NL;
		}

		// the direction from a spot to the nearest point of a glowing rectangle (as
		// DevoRectLight works it out)
		vec3 DevoRectNearestDir( in vkUniformLightEntry_t light, in vec3 position )
		{
			vec3 n = light.normal.xyz;
			float halfU = length( light.axis.xyz );
			vec3 uDir = light.axis.xyz / max( halfU, 1e-4 );
			vec3 vDir = normalize( cross( n, uDir ) );
			vec3 c = light.origin.xyz;
			vec3 d = position - c;
			vec3 nearest = c + uDir * clamp( dot( d, uDir ), -halfU, halfU ) + vDir * clamp( dot( d, vDir ), -light.axis.w, light.axis.w );
			vec3 toL = nearest - position;
			float dl = length( toL );
			return dl > 1e-4 ? toL / dl : n;
		}

		/*
		DevoGI real-time sun shadow: how much sun reaches this spot, 0..1, from the two
		shadow maps ("cascades") drawn from the sun this frame: a sharp one around the
		player and a coarse one across the map, side by side in one image. The lookup is
		pushed a little off the surface and towards the sun, so a surface never shadows
		itself ("acne"). 16 lookups over 4x4 shadow-map pixels (each already smoothed
		2x2 by the hardware) give soft edges.
		*/

		// one cascade: -1 when the spot is outside it, otherwise the light 0..1, and
		// 'edge' tells how close to the cascade's border it is (0 centre .. 1 border)
		float DevoSunShadowCascade( in mat4 mvp, in float cascade, in vec3 p, out float edge )
		{
			edge = 1.0;
			vec4 clip = mvp * vec4( p, 1.0 );
			vec3 ndc = clip.xyz / clip.w;
			vec2 fromCentre = abs( ndc.xy );
			edge = max( fromCentre.x, fromCentre.y );
			if ( edge >= 0.98 || ndc.z <= 0.0 || ndc.z >= 1.0 )
				return -1.0;

			vec4 params = u_lights.devo_shadow_params;
			// this cascade's half of the top rows of the image (the near-lamp shadow
			// tiles sit below them): the cascades are W/2 pixels tall, params.z = 1 / height
			vec2 uv = vec2( ( ndc.x * 0.5 + 0.5 + cascade ) * 0.5,
				( ndc.y * 0.5 + 0.5 ) * ( 0.5 / params.y ) * params.z );
			float sum = 0.0;
			for ( int y = 0; y < 4; y++ )
				for ( int x = 0; x < 4; x++ )
					sum += texture( devo_shadow_map, vec3( uv + ( vec2( x, y ) - 1.5 ) * params.yz, ndc.z ) );
			return sum / 16.0;
		}

		float CalcDevoSunShadow( in vec3 position, in vec3 vertexNormal, in vec3 sunDir, in float bakedVis, in bool bakedExact )
		{
			vec4 params = u_lights.devo_shadow_params;
			if ( params.x < 0.5 )
				return bakedVis;

			vec3 offsetDir = vertexNormal + sunDir;
			float edgeNear, edgeFar;
			float nearVis = DevoSunShadowCascade( u_lights.devo_shadow_mvp0, 0.0,
				position + offsetDir * u_lights.devo_shadow_offset.x, edgeNear );
			float farVis = DevoSunShadowCascade( u_lights.devo_shadow_mvp1, 1.0,
				position + offsetDir * u_lights.devo_shadow_offset.y, edgeFar );

			// (as in the beta 0.0.1 release: the far view out to its own distance, the near
			// one on top, and on the level the darker of that and the bake - live shadows
			// reach as far as the far view, and its coarser pixels keep them a little soft)
			// far cascade, fading into the bake right at its own border
			float vis = bakedVis;
			if ( farVis >= 0.0 )
				vis = mix( farVis, bakedVis, clamp( ( edgeFar - params.w ) / ( 0.98 - params.w ), 0.0, 1.0 ) );
			// near cascade on top, fading into the far one at its border
			if ( nearVis >= 0.0 )
				vis = mix( nearVis, vis, clamp( ( edgeNear - params.w ) / ( 0.98 - params.w ), 0.0, 1.0 ) );
			// On the level itself the baked sun shadow is exact, while the shadow maps look a
			// little off the surface and can let a strip of sun in at a wall's foot. So the
			// level keeps its baked shadow and the maps only add what moves. (Models get their
			// baked value from the coarse probes, so they use the maps as they are.)
			return bakedExact ? min( vis, bakedVis ) : vis;
		}

		/*
		DevoGI near-lamp shadows: how much of a light right by the player reaches this
		spot past the things that move (players, weapons, doors), 0..1. The light looked
		at them from the middle of a cube, one 90 degree view per side, each in its own
		tile of the shadow image (only the sides that had something moving in them).
		The level's own shadows are not in here - they are baked.
		*/
		float DevoLampShadow( in int slot, in vec3 position, in vec3 vertexNormal, in vec3 lampOrigin )
		{
			vec4 faces = u_lights.devo_lamp_shadow[slot * 2];
			vec4 more = u_lights.devo_lamp_shadow[slot * 2 + 1];
			vec3 d = position - lampOrigin;
			vec3 ad = abs( d );
			// the side of the cube this spot lies behind
			float tile;
			if ( ad.x >= ad.y && ad.x >= ad.z )
				tile = d.x > 0.0 ? faces.x : faces.y;
			else if ( ad.y >= ad.z )
				tile = d.y > 0.0 ? faces.z : faces.w;
			else
				tile = d.z > 0.0 ? more.x : more.y;
			if ( tile < -0.5 )
				return 1.0;		// nothing moving on that side of the light

			// look a little off the surface and towards the light (no self-shadowing
			// "acne"): one shadow pixel grows with distance from the light
			float dist = max( length( d ), 1.0 );
			float push = more.z * dist + 0.5;
			vec3 p = position + vertexNormal * push - ( d / dist ) * push;
			int t = int( tile + 0.5 );
			vec4 clip = u_lights.devo_lamp_shadow_mvp[t] * vec4( p, 1.0 );
			if ( clip.w <= 0.0 )
				return 1.0;
			vec3 ndc = clip.xyz / clip.w;
			if ( ndc.z <= 0.0 || ndc.z >= 1.0 )
				return 1.0;

			vec4 params = u_lights.devo_lamp_shadow_params;
			vec2 pixel = u_lights.devo_shadow_params.yz;			// one pixel of the image
			// the tiles start right below the sun's cascades (half the image's width tall)
			vec2 tileOrigin = vec2( mod( float( t ), params.w ), floor( float( t ) / params.w ) ) * params.yz
				+ vec2( 0.0, ( 0.5 / pixel.x ) * pixel.y );
			vec2 lo = tileOrigin + pixel * 1.5, hi = tileOrigin + params.yz - pixel * 1.5;
			vec2 uv = tileOrigin + clamp( ndc.xy * 0.5 + 0.5, 0.0, 1.0 ) * params.yz;
			// 3x3 lookups (each smoothed 2x2 by the hardware): soft edges
			float sum = 0.0;
			for ( int y = -1; y <= 1; y++ )
				for ( int x = -1; x <= 1; x++ )
					sum += texture( devo_shadow_map, vec3( clamp( uv + vec2( x, y ) * pixel, lo, hi ), ndc.z ) );
			return sum / 9.0;
		}

		// DevoGI: the light that moving things (players, items, doors) keep off this spot, in
		// light units - the reflections are dimmed by the same share (see gen_frag)
		vec3 devoBlockedLight = vec3( 0.0 );
		int devoDbgLamps = 0;	// (test switch 65536: lamps in reach this spot works through)

		// how much of a lamp a spot sees, from the baked masks: its channel's value
		// (picked with plain selects: indexing the masks by a number known only while the
		// shader runs made the GPU keep them in slow memory instead of its registers)
		float DevoMaskVis( in vec4 devoMasks[DEVO_MASK_LAYERS_MAX], in float channel )
		{
			int c = clamp( int( channel + 0.5 ), 0, DEVO_MASK_LAYERS_MAX * 4 - 1 );
			int l = c >> 2, k = c & 3;
			vec4 layer = l == 0 ? devoMasks[0] : ( l == 1 ? devoMasks[1] : ( l == 2 ? devoMasks[2] : devoMasks[3] ) );
			return k == 0 ? layer.x : ( k == 1 ? layer.y : ( k == 2 ? layer.z : layer.w ) );
		}

		vec3 CalcDynamicLightContribution(
			in float roughness,
			in vec3 N,
			in vec3 E,
			in vec3 viewOrigin,
			in vec3 viewDir,
			in float NE,
			in vec3 diffuse,
			in vec3 specular,
			in vec3 vertexNormal,
			in float devoSunVis,
			in bool devoAllowed,
			in vec4 devoMasks[DEVO_MASK_LAYERS_MAX],
			in bool devoMaskMode,
			in bool devoLow,
			in bool devoLampsBaked,
			in bool devoBakedDir,		// the baked light's direction draws the relief (DevoBakedLamp), low spec and high spec alike
			in bool devoFullBake )		// high spec beyond the circle: all light baked, no light source's
										// real-time shadow - only the game's own lights (sabers, shots)
		{
			vec3 outColor = vec3(0.0);
			vec3 position = viewOrigin - viewDir;

			/*
			Tiled light culling: only the lights that can reach this part of the screen
			(R_DevoGI_TileLights) are looked at. A light that can't reach a tile adds
			nothing there anyway, so the picture is the same - with far less work in rooms
			full of lamps.
			*/
			uvec4 devoTileBits = uvec4( 0xffffffffu );
			/*
			Height self-shadowing (DevoHeightShadow) for the lamps whose light here is strong
			enough to show it - more than 6 lightmap steps - and at most 4 of them per pixel:
			it costs 9 texture reads per lamp, and with dozens of lamps in reach it made high
			spec crawl. Every other lamp still lights, shines and turns to the normal map;
			only the tiny shadows its weak light would leave inside the texture are left
			out. (The sun always gets it.)
			*/
			int devoHeightBudget = 4;
			float devoHeightMin = 6.0 * max( u_lights.devo_sun_color.w, 1e-5 );
			if ( u_lights.devo_tile_rect.z > 0.0 && u_lights.devo_tile_rect.w > 0.0 ) {
				vec2 tuv = ( gl_FragCoord.xy - u_lights.devo_tile_rect.xy ) / u_lights.devo_tile_rect.zw;
				ivec2 t = clamp( ivec2( floor( tuv * vec2( DEVO_TILE_COLS, DEVO_TILE_ROWS ) ) ), ivec2( 0 ), ivec2( DEVO_TILE_COLS - 1, DEVO_TILE_ROWS - 1 ) );
				devoTileBits = u_lights.devo_tile_mask[t.y * DEVO_TILE_COLS + t.x];
				// and of those, only the ones reaching this pixel's distance from the camera:
				// a lamp in the next room far behind leaves a near wall's pixels alone
				float zView = dot( position, u_lights.devo_view_fwd.xyz ) - u_lights.devo_view_fwd.w;
				int slice = int( floor( log2( max( zView, DEVO_SLICE_NEAR ) / DEVO_SLICE_NEAR ) * DEVO_SLICES_PER_OCTAVE ) );
				if ( ( int( u_lights.devo_far.z ) & 2048 ) == 0 )	// (test switch 2048: no distance slices)
					devoTileBits &= u_lights.devo_slice_mask[clamp( slice, 0, DEVO_SLICES - 1 )];
			}

			// a low spec spot looks only at the start of the list: the game's own lights and
			// the light sources throwing a character's shadow (see devo_far) - in high spec
			// beyond the circle, the dozens of live lamps after them are never even read
			int devoCount = int( u_lights.num_lights );
			if ( devoLow )
				devoCount = min( devoCount, int( u_lights.devo_far.x ) );
			if ( ( int( u_lights.devo_far.z ) & 32 ) != 0 )
				devoCount = 0;		// (test switch: no light list)
			if ( devoFullBake )
				devoCount = min( devoCount, int( u_lights.devo_far.y ) );

			/*
			High spec, on a map surface: of the lamps in reach, the baked masks let through only
			the ones whose mask channel lights this spot (a lamp behind a wall is dark here).
			Each channel's lamps are listed (devo_chan_mask, see R_DevoGI_TileLights), so the
			spot keeps only the lamps of its lit channels - plus the ones drawn regardless (the
			game's own lights, coloured lamps without a mask, the lamps throwing the shadows of
			what moves). A room lists dozens of lamps; a spot is reached by a few, and now
			walks only those. The same lamps as the mask check in the loop lets through, so
			the picture is the same.
			*/
			if ( devoMaskMode && !devoLow && devoAllowed && !devoLampsBaked && ( int( u_lights.devo_far.z ) & 4096 ) == 0 ) {	// (test switch 4096: no channel lists)
				uvec4 rel = u_lights.devo_chan_mask[DEVO_MASK_CHANNELS];
				int devoChannels = min( int( u_lights.devo_mask_layers + 0.5 ), DEVO_MASK_LAYERS_MAX ) * 4;
				// (a loop of fixed length: unrolled, every channel read straight from a register)
				for ( int c = 0; c < DEVO_MASK_LAYERS_MAX * 4; c++ ) {
					if ( c < devoChannels && c != 3 && devoMasks[c >> 2][c & 3] > 0.0 )		// (channel 3: the contact shadows)
						rel |= u_lights.devo_chan_mask[c];
				}
				devoTileBits &= rel;
			}

			// only the lights still set: each word's bits, lowest first
			for ( int w = 0; w < 4; w++ )
			{
			uint devoWord = devoTileBits[w];
			while ( devoWord != 0u )
			{
				int i = w * 32 + findLSB( devoWord );
				devoWord &= devoWord - 1u;
				if ( i >= devoCount )
					break;

				vkUniformLightEntry_t light = u_lights.light[i];
				// origin.w = type + 10 * ( mask channel + 1 ) + 1000 * ( shadow slot + 1 )
				bool devoLamp = mod( light.origin.w, 10.0 ) > 0.5;
				// a vertex-lit map model whose vertex colours hold the light sources' baked light,
				// soft shadows and all: drawn live as well, a lamp lit it again, through walls
				if ( devoLampsBaked && devoLamp )
					continue;

				/*
				DevoGI low spec: all the light is baked, and a light source is only here
				because a character close to it has a real-time shadow view. Where the
				character blocks it, its baked light comes back out of the lightmap - as
				much as the light's baked mask says reaches this spot, so never through a
				wall. Nothing is added: no live light, no highlights.
				*/
				if ( devoLow && devoLamp ) {	// (the game's own lights - sabers, shots - stay as they are)
					if ( !devoMaskMode )
						continue;
					float slotL = floor( light.origin.w / 1000.0 ) - 1.0;
					float channelL = floor( mod( light.origin.w, 1000.0 ) / 10.0 ) - 1.0;
					if ( channelL < 0.0 )
						continue;
					bool shadowSlot = slotL >= 0.0 && slotL < u_lights.devo_lamp_shadow_params.x;
					// with the baked light's direction, the bumps come from DevoBakedLamp: only
					// a character's shadow is left to draw here
					if ( devoBakedDir && !shadowSlot )
						continue;
					vec3  Ll = light.origin.xyz - position;
					float d2 = dot( Ll, Ll );
					float r2 = light.radius * light.radius;
					if ( d2 > r2 )
						continue;
					float att = CalcDevoLampAttenuation( light, Ll / sqrt( d2 ), d2, r2 );
					Ll /= sqrt( d2 );
					float vis = DevoMaskVis( devoMasks, channelL );
					float NLgeom = clamp( dot( vertexNormal, Ll ), 0.0, 1.0 );
					float hsL = 1.0;
					if ( devoHeightOn && devoHeightBudget > 0 && att * max( light.color.r, max( light.color.g, light.color.b ) ) > devoHeightMin ) {
						hsL = DevoHeightShadow( Ll );
						devoHeightBudget--;
					}
					float NLbump = clamp( dot( N, Ll ), 0.0, 1.0 ) * hsL;
					// the baked light turned to the normal map: only the difference, so the
					// brightness stays as baked and the bumps show
					if ( !devoBakedDir )
						outColor += light.color * ( att * vis * ( NLbump - NLgeom ) ) * diffuse;
					if ( shadowSlot ) {
						float strength = u_lights.devo_lamp_shadow[int( slotL ) * 2 + 1].w;
						float blocked = ( 1.0 - DevoLampShadow( int( slotL ), position, vertexNormal, light.origin.xyz ) ) * strength;
						outColor -= light.color * ( att * NLbump * vis * blocked ) * diffuse;
						devoBlockedLight += light.color * ( att * NLbump * vis * blocked );
					}
					continue;
				}
				if ( devoLamp && !devoAllowed ) {
					continue;	// this surface already has the lamps baked in
				}

				/*
				On a map surface, the baked mask says whether a lamp reaches this spot at all - a
				wall between them leaves it dark. That is read first: a lamp the mask shuts out
				(most of the many lamps listed in a room are behind walls) is passed over at once,
				before its distance, its shape, the shadows of what moves and the height field's
				shadow are worked out only to be thrown away (it added nothing there either way).
				*/
				if ( devoLamp && devoMaskMode ) {
					float channelE = floor( mod( light.origin.w, 1000.0 ) / 10.0 ) - 1.0;
					if ( channelE < 0.0 ) {
						float slotE = floor( light.origin.w / 1000.0 ) - 1.0;
						bool nearE = slotE >= 0.0 && slotE < u_lights.devo_lamp_shadow_params.x;
						if ( mod( light.origin.w, 10.0 ) <= 3.5 && !nearE )
							continue;
					} else {
						float visE = DevoMaskVis( devoMasks, channelE );
						if ( visE <= 0.0 )
							continue;
					}
				}
				if ( ( int( u_lights.devo_far.z ) & 16384 ) != 0 )
					continue;	// (test switch 16384: every lamp stops right after the mask check)

				vec3  L  = light.origin.xyz - position;
				float sqrLightDist = dot(L, L);

				// sunny, skip if light is out of radius
				float radiusSqr = light.radius * light.radius;
				if (sqrLightDist > radiusSqr) {
					continue;
				}
				devoDbgLamps++;
				if ( ( int( u_lights.devo_far.z ) & 32768 ) != 0 )
					continue;	// (test switch 32768: every lamp in reach stops before its light is worked out)

				float attenuation;
				// a glowing rectangle (axis.w > 0): lit by its whole area, see DevoRectLight
				bool devoRect = devoLamp && light.axis.w > 0.0 && dot( light.axis.xyz, light.axis.xyz ) > 0.0;
				const bool devoRectLamp = devoRect && ( int( u_lights.devo_far.z ) & 512 ) == 0;
				/*
				The exact rectangle only near it: from four times its size on, the point formula
				gives about the same light, for a fraction of the work. About, not exactly - light
				and direction jumped a little where one took over from the other, and on a shiny
				floor the highlight (and the reflection dimmed by it) showed a circle there. Between
				three and four times its size the two now blend smoothly - only the brightness: the
				light's direction is always the one to the rectangle's nearest point (blended too, it
				bent the highlight there as if seen through water).
				*/
				float devoRectShare = 0.0;
				if ( devoRect ) {
					float size = max( length( light.axis.xyz ), light.axis.w );
					float d = sqrt( sqrLightDist );
					devoRectShare = ( int( u_lights.devo_far.z ) & 512 ) == 0 ? 1.0 - smoothstep( 3.0 * size, 4.0 * size, d ) : 0.0;	// (test switch 512)
					devoRect = devoRectShare > 0.0;
				}
				if ( devoRect ) {
					vec3 Lrect = L;
					float aRect = DevoRectLight( light, position, N, sqrLightDist, radiusSqr, Lrect );
					if ( devoRectShare < 1.0 ) {
						float aPoint = CalcDevoLampAttenuation( light, L / sqrt( sqrLightDist ), sqrLightDist, radiusSqr );
						attenuation = mix( aPoint, aRect, devoRectShare );
					} else {
						attenuation = aRect;
					}
					L = DevoRectNearestDir( light, position );
				} else if ( devoLamp ) {
					attenuation = CalcDevoLampAttenuation( light, L / sqrt(sqrLightDist), sqrLightDist, radiusSqr );
				} else {
					attenuation = CalcLightAttenuation(light.radius * light.radius / sqrLightDist);
				}
				// (a glowing rectangle far off as well: its light comes from its nearest point)
				if ( devoRectLamp && !devoRect ) {
					L = DevoRectNearestDir( light, position );
					devoRect = true;	// (L is a direction already)
				}

				// sunny, skip lights with negligible intensity
				// (DevoGI lamps keep their strength in the colour and their attenuation is
				// plain 1 / distance^2 - below 0.001 from about 32 units on - so for them it
				// is the light actually arriving that must be negligible)
				float arriving = devoLamp ? attenuation * max( light.color.r, max( light.color.g, light.color.b ) ) : attenuation;
				/*
				A DevoGI lamp's light doesn't stop at a hard edge: below 0.001 it fades out
				smoothly down to 0.0005 (everything above stays exactly as it was). The plain
				light never showed that edge, but on a shiny floor its highlight - many times
				the light - drew a sharp circle where the lamp was dropped.
				*/
				if ( arriving < ( devoLamp ? 0.0005 : 0.001 ) ) {
					continue;
				}
				if ( devoLamp )
					attenuation *= smoothstep( 0.0005, 0.001, arriving );

				if ( !devoRect )
					L /= sqrt(sqrLightDist);

				// DevoGI near-lamp shadows: the shadows of moving things (see DevoLampShadow)
				// (faded in by distance - strength 0..1 - so they never pop)
				float moverVis = 1.0, nearStrength = 0.0;
				float slot = floor( light.origin.w / 1000.0 ) - 1.0;
				bool nearLamp = slot >= 0.0 && slot < u_lights.devo_lamp_shadow_params.x;
				if ( nearLamp ) {
					nearStrength = u_lights.devo_lamp_shadow[int( slot ) * 2 + 1].w;
					moverVis = mix( 1.0, DevoLampShadow( int( slot ), position, vertexNormal, light.origin.xyz ), nearStrength );
				}

				/*
				A lamp on a map surface, with the baked light's direction drawing the relief and no
				shadow of anything moving to cast: all it adds here is its highlight, times
				dot( N, L ). Facing away from the spot's normal map, that is nothing - so its
				height shadow (9 texture reads) and highlight aren't worked out. (Its turn at the
				height shadows still counts, so the lamps after it get exactly the ones they got.)
				*/
				bool devoFacingAway = devoLamp && devoMaskMode && devoBakedDir && !nearLamp && dot( N, L ) <= 0.0
					&& ( int( u_lights.devo_far.z ) & 8192 ) == 0;	// (test switch 8192: always worked out)
				if ( devoFacingAway ) {
					if ( devoHeightOn && devoHeightBudget > 0 && arriving > devoHeightMin && ( int( u_lights.devo_far.z ) & 256 ) == 0 )
						devoHeightBudget--;
					continue;
				}

				vec3  H  = normalize(L + E);
				float hsLamp = 1.0;
				if ( devoHeightOn && devoHeightBudget > 0 && arriving > ( devoLamp ? devoHeightMin : 0.05 ) && ( int( u_lights.devo_far.z ) & 256 ) == 0 ) {
					hsLamp = DevoHeightShadow( L );
					devoHeightBudget--;
				}
				float NL = clamp(dot(N, L), 0.0, 1.0) * hsLamp;
				float LH = clamp(dot(L, H), 0.0, 1.0);
				float NH = clamp(dot(N, H), 0.0, 1.0);
				float VH = clamp(dot(E, H), 0.0, 1.0);

				// On a lightmapped surface the lamp's light and soft shadows are already
				// baked, so live it only adds its highlight, as far as the baked mask says
				// this spot sees the lamp. A lamp without a mask channel stays baked only -
				// unless it is one of the near lamps: up close it is drawn live too, taken as
				// seen from everywhere it reaches, fading in with its strength.
				if ( devoLamp && devoMaskMode ) {
					float channel = floor( mod( light.origin.w, 1000.0 ) / 10.0 ) - 1.0;
					float vis;
					bool colored = mod( light.origin.w, 10.0 ) > 3.5;
					if ( channel < 0.0 ) {
						if ( colored )
							vis = 1.0;		// coloured: drawn live everywhere, even without a mask
						else if ( !nearLamp )
							continue;
						else
							vis = nearStrength;
					} else {
						// channels 0-3 are the mask's first layer, 4-7 its second, and so on
						vis = DevoMaskVis( devoMasks, channel );
					}
					if ( vis <= 0.0 )
						continue;
					vec3 lit = light.color * ( attenuation * NL * vis );
					devoBlockedLight += lit * ( 1.0 - moverVis );
					if ( colored ) {
						// a coloured lamp isn't in the lightmap: all of its light is drawn here,
						// inside its baked shadows (the mask) and the shadows of moving things
						outColor += lit * ( diffuse + CalcSpecular(specular, NH, NL, NE, LH, VH, roughness) ) * moverVis;
						continue;
					}
					if ( ( int( u_lights.devo_far.z ) & 1024 ) == 0 )	// (test switch 1024)
					outColor += lit * CalcSpecular(specular, NH, NL, NE, LH, VH, roughness) * moverVis;
					// the baked light turned to the normal map and the height field: only the
					// difference, so the brightness stays as baked and the relief shows (as in
					// low spec)
					// (with the baked light's direction, DevoBakedLamp turns all of the baked light,
					// this lamp's too: it isn't turned twice)
					if ( !devoBakedDir )
						outColor += light.color * ( attenuation * vis * ( NL - clamp( dot( vertexNormal, L ), 0.0, 1.0 ) ) ) * diffuse * moverVis;
					// where a mover blocks the lamp, take its baked light back out
					// (the same amount, see CalcDevoLampAttenuation): that's the shadow
					outColor -= lit * diffuse * ( 1.0 - moverVis );
					continue;
				}

				vec3 reflectance = diffuse + CalcSpecular(specular, NH, NL, NE, LH, VH, roughness);

				outColor += light.color * reflectance * attenuation * NL * moverVis;
				devoBlockedLight += light.color * ( attenuation * NL * ( 1.0 - moverVis ) );
			}
			}

			// DevoGI low spec: where a character blocks the sun, the sun's baked light comes
			// back out - as much as the bake says this spot sees the sun (devoSunVis), so a
			// shadow never shows under a roof. The sun's shadow map holds the characters only.
			// The baked sun is also turned to the normal map per pixel (only the difference),
			// so sunlit bumps show as in high spec.
			/*
			With the baked light's direction (devoBakedDir) the sun's bumps come from
			DevoBakedLamp, and the sun kept off a spot counts as high spec counts it: all of
			it, by walls as by characters - indoors, where the whole sun is kept off, the
			room's reflection dims as it does in high spec (see gen_frag).
			*/
			if ( ( int( u_lights.devo_far.z ) & 64 ) == 0 && devoLow && dot( vertexNormal, u_lights.devo_sun_dir.xyz ) > ( devoBakedDir ? -0.2 : 0.0 ) && ( devoSunVis > 0.0 || devoBakedDir ) )
			{
				vec3  L  = u_lights.devo_sun_dir.xyz;
				float blockedVis = ( devoSunVis > 0.0 && !devoFullBake ) ? CalcDevoSunShadow( position, vertexNormal, L, 1.0, false ) : 1.0;
				float NLgeom = clamp( dot( vertexNormal, L ), 0.0, 1.0 );
				float NLbump = clamp( dot( N, L ), 0.0, 1.0 ) * DevoHeightShadow( L );
				if ( !devoBakedDir )
					outColor += u_lights.devo_sun_color.rgb * diffuse * ( devoSunVis * ( NLbump - NLgeom ) );
				outColor -= u_lights.devo_sun_color.rgb * diffuse * ( NLbump * devoSunVis * ( 1.0 - blockedVis ) );
				devoBlockedLight += u_lights.devo_sun_color.rgb * ( NLbump * ( devoBakedDir ? max( 1.0 - devoSunVis * blockedVis, 0.0 ) : devoSunVis * ( 1.0 - blockedVis ) ) );
			}

			// DevoGI: the sun, live, with its baked shadow (devoSunVis) until the
			// renderer draws its own sun shadows
			if ( ( int( u_lights.devo_far.z ) & 64 ) == 0 && devoAllowed && u_lights.devo_sun_dir.w > 0.5 && u_lights.devo_sun_dir.w < 1.5 && dot( vertexNormal, u_lights.devo_sun_dir.xyz ) > -0.2 )
			{
				vec3  L  = u_lights.devo_sun_dir.xyz;
				devoSunVis = CalcDevoSunShadow( position, vertexNormal, L, devoSunVis, devoMaskMode );
				vec3  H  = normalize(L + E);
				float NL = clamp(dot(N, L), 0.0, 1.0) * DevoHeightShadow( L );
				float LH = clamp(dot(L, H), 0.0, 1.0);
				float NH = clamp(dot(N, H), 0.0, 1.0);
				float VH = clamp(dot(E, H), 0.0, 1.0);

				vec3 reflectance = diffuse + CalcSpecular(specular, NH, NL, NE, LH, VH, roughness);

				outColor += u_lights.devo_sun_color.rgb * reflectance * NL * devoSunVis;
				// all the sun kept off this spot - by walls as by players - counts: a shadow lies
				// over the reflections as well (see gen_frag)
				devoBlockedLight += u_lights.devo_sun_color.rgb * ( NL * max( 1.0 - devoSunVis, 0.0 ) );
			}

			return outColor;
		}
	#endif
#endif

#endif