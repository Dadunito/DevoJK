// DevoJK ray-traced reflections: a ray through the map's tree of boxes (tr_devo_rt.cpp),
// and what it sees where it hits - shared by the reflections' pass (ssr_rays.frag) and
// glass, which isn't in the depth image the pass works from and so shoots its own rays
// while it is drawn (gen_frag).
// Needs, declared before it: rt_nodes, rt_tris, rt_shades (the buffers), rt_light (the
// light atlas), RAY_FAR and MAX_VISITS.

// the light atlas holds bytes: the bake's light is half of what reaches the screen
// (the lightmaps' usual overbright)
#define LIGHT_SCALE	2.0
// a glowing stage is drawn brighter than its texture (the glow pass and the bloom on top)
#define GLOW_SCALE	2.0

// how far along the ray it enters the box, or a miss (larger than tMax)
float ray_box( vec3 o, vec3 invD, vec3 bmin, vec3 bmax, float tMax )
{
	vec3 t0 = ( bmin - o ) * invD;
	vec3 t1 = ( bmax - o ) * invD;
	vec3 lo = min( t0, t1 ), hi = max( t0, t1 );
	float tIn = max( max( lo.x, lo.y ), max( lo.z, 0.0 ) );
	float tOut = min( min( hi.x, hi.y ), min( hi.z, tMax ) );
	return tIn <= tOut ? tIn : 1e30;
}

// the nearest triangle hit along the ray, up to tMax; visits counts the work. hitTri and
// hitUV: which triangle, and where on it (-1: none)
float trace( vec3 o, vec3 d, out int visits, out int hitTri, out vec2 hitUV )
{
	hitTri = -1;
	hitUV = vec2( 0.0 );
	vec3 invD = 1.0 / mix( d, vec3( 1e-8 ), lessThan( abs( d ), vec3( 1e-8 ) ) );
	float tBest = RAY_FAR;
	int stack[32];
	int sp = 0;
	int node = 0;
	visits = 0;
	if ( ray_box( o, invD, rt_nodes[0].xyz, rt_nodes[1].xyz, tBest ) > tBest )
		return tBest;

	for ( ;; ) {
		visits++;
		if ( visits > MAX_VISITS )
			break;
		vec4 a = rt_nodes[node * 2], b = rt_nodes[node * 2 + 1];
		int count = floatBitsToInt( b.w );
		int first = floatBitsToInt( a.w );
		if ( count > 0 ) {
			// a leaf: its triangles (Moeller-Trumbore)
			for ( int i = first; i < first + count; i++ ) {
				vec3 v0 = rt_tris[i * 3].xyz, e1 = rt_tris[i * 3 + 1].xyz, e2 = rt_tris[i * 3 + 2].xyz;
				vec3 p = cross( d, e2 );
				float det = dot( e1, p );
				if ( abs( det ) < 1e-7 )
					continue;
				float inv = 1.0 / det;
				vec3 s = o - v0;
				float u = dot( s, p ) * inv;
				if ( u < 0.0 || u > 1.0 )
					continue;
				vec3 q = cross( s, e1 );
				float v = dot( d, q ) * inv;
				if ( v < 0.0 || u + v > 1.0 )
					continue;
				float t = dot( e2, q ) * inv;
				if ( t > 0.0 && t < tBest ) {
					tBest = t;
					hitTri = i;
					hitUV = vec2( u, v );
				}
			}
		} else {
			// two children: the nearer one first, the other kept for later
			int l = first, r = first + 1;
			float tl = ray_box( o, invD, rt_nodes[l * 2].xyz, rt_nodes[l * 2 + 1].xyz, tBest );
			float tr = ray_box( o, invD, rt_nodes[r * 2].xyz, rt_nodes[r * 2 + 1].xyz, tBest );
			if ( tl > tr ) {
				int tmp = l; l = r; r = tmp;
				float tt = tl; tl = tr; tr = tt;
			}
			if ( tl < 1e29 ) {
				if ( tr < 1e29 && sp < 32 )
					stack[sp++] = r;
				node = l;
				continue;
			}
		}
		// back to the next box kept for later (skipped if a hit already lies before it)
		bool found = false;
		while ( sp > 0 ) {
			int n = stack[--sp];
			if ( ray_box( o, invD, rt_nodes[n * 2].xyz, rt_nodes[n * 2 + 1].xyz, tBest ) < 1e29 ) {
				node = n;
				found = true;
				break;
			}
		}
		if ( !found )
			break;
	}
	return tBest;
}

// what a ray sees on the triangle it hit, at bary: the texture's average colour lit by the
// full bake (or by its corners' colours), and its own glow
vec3 rt_seen( int tri, vec2 bary )
{
	vec4 s0 = rt_shades[tri * 5], s1 = rt_shades[tri * 5 + 1];
	vec3 albedo = rt_shades[tri * 5 + 2].rgb, extra = rt_shades[tri * 5 + 3].rgb, glow = rt_shades[tri * 5 + 4].rgb;
	vec3 light;
	if ( s1.z > 0.5 ) {
		light = extra;
	} else {
		vec2 uv = s0.xy * ( 1.0 - bary.x - bary.y ) + s0.zw * bary.x + s1.xy * bary.y;
		light = textureLod( rt_light, uv, 0.0 ).rgb * LIGHT_SCALE;
	}
	return albedo * light + glow * GLOW_SCALE;
}
