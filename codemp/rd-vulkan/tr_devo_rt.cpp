/*
===========================================================================
DevoJK - ray-traced reflections: the map's triangles and their looks for the rays

Screen-space reflections only know what is on the screen, and stop at its edges. These
rays are shot against the map itself, so a reflection is found wherever the reflected
thing is - on the screen or not.

The rays are followed on the GPU, in the reflections' trace pass (ssr_rays.frag, when
r_devoRT is on). They need the map's triangles in a form
they can search quickly: a tree of boxes (a bounding volume hierarchy). Each box holds
two smaller boxes, down to boxes of a few triangles each; a ray only looks inside the
boxes it passes through, so it tests a few dozen triangles instead of all of them.

The tree is built here when the map loads (R_DevoRT_BuildWorld), from the solid, drawn
surfaces of the world itself - not the sky, not see-through surfaces, not doors or
lifts (those move). It goes to the GPU the first time the trace pass needs it
(vk_devo_rt_ready).

What a ray shows where it hits: the surface's texture, as its average colour (the
reflections are soft anyway), lit by the full bake - the lamps, the sun and the bounce
light together, as low spec shows them. High spec (r_devoGI_live 1) draws its lamps live
and hands the GPU only the bounce light, so the full bake's pages are kept here, at half
their size, while the map loads (R_DevoRT_SetBakedLight). Surfaces lit by their corners
(map models) use their corner colours; glowing stages add their own light.
r_devoRTView shows the rays' distances, their cost, or these colours.

This file is part of DevoJK by Devoted, licensed under GPLv2.
===========================================================================
*/

#include "tr_local.h"
#include <vector>
#include <algorithm>

cvar_t	*r_devoRT;
cvar_t	*r_devoRTView;
cvar_t	*r_devoRTQuality;

// one box of the tree, as the shader reads it (two vec4s): the box's corners, and in
// their w either the first of its two children (count 0) or its first triangle and
// how many it has
struct rtNode {
	float	mins[3];
	int		first;
	float	maxs[3];
	int		count;
};

// one triangle, as the shader reads it (three vec4s): a corner and the two edges from
// it, as the ray test wants them. w of the corner: which surface it belongs to
struct rtTri {
	float	v0[3];
	int		surface;
	float	e1[4];
	float	e2[4];
};

// how a triangle looks, as the shader reads it (five vec4s), in the same order as the
// triangles: its corners' places in the light atlas (uv0.xy uv1.xy, uv2.xy, how it is
// lit, -), its texture's average colour, the light of a surface lit by its corners (the
// average of their colours), and the light it gives off itself (a glow)
struct rtShade {
	float	uv01[4];
	float	uv2[2];
	float	vertexLit;		// 1: lit by its corners (light = extra), 0: by the light atlas
	float	pad;
	float	albedo[4];
	float	extra[4];
	float	glow[4];
};

// what the tree is built from: a triangle's corners, its box's centre, its looks
struct rtBuildTri {
	vec3_t	v[3];
	vec3_t	mins, maxs;
	vec3_t	centre;
	int		surface;
	rtShade	shade;
};

// how a surface looks, worked out once for all its triangles
struct rtLook {
	float	albedo[3];
	float	glow[3];
	int		page;			// its lightmap page, or -1: lit by its corners
};

static struct {
	std::vector<rtNode>		nodes;
	std::vector<rtTri>		tris;
	std::vector<rtShade>	shades;
	const world_t			*world;		// the map they are from
	int						loads;		// counts the maps built: every map's world sits at the
										// same address, so the pointer alone can't tell them apart
	image_t					*light;		// the light atlas, or NULL

	// the full bake's pages, halved, waiting for the map's surfaces (R_DevoRT_SetBakedLight)
	std::vector<byte>		baked;		// RGB
	int						bakedPages, bakedSize;
	// the light atlas: the pages side by side, gridX across (the same grid as the lightmap
	// atlas when the renderer makes one, so the surfaces' coordinates fit it as they are)
	int						gridX, gridY;
} rtData;

static void vk_devo_rt_models_destroy( void );	// (the moving models' buffer, below)
static void vk_devo_rt_glass_destroy( void );	// (glass's own set, below)

static struct {
	VkBuffer				buffer;
	VkDeviceMemory			memory;
	VkDescriptorSetLayout	setLayout;
	VkDescriptorPool		pool;
	VkDescriptorSet			set;
	const world_t			*world;		// the map the buffer holds
	int						loads;		// and which build of it (rtData.loads)
	VkDescriptorBufferInfo	info[3];	// where the boxes, triangles and looks lie in it (for glass)
} rtGpu;

// glass's own set (see Glass, below)
static struct {
	VkDescriptorSetLayout	layout;
	VkDescriptorPool		pool;
	VkDescriptorSet			set;		// the rays' data
	VkDescriptorSet			dummy;		// stand-ins
	VkBuffer				dummyBuffer;
	VkDeviceMemory			dummyMemory;
	int						loads;		// which build the set holds (rtData.loads), 0 = none
	VkImageView				picture;	// the picture it holds
	VkImageView				light;		// and the light atlas
	qboolean				stale;		// a map was loaded: its images are new, the white one too
} rtGlass;

/*
=============
Collecting the triangles
=============
*/

// a corner as the triangles are collected: its place, its lightmap coordinates, its colour
struct rtCorner {
	const float	*xyz;
	const float	*lm;
	const byte	*colour;
};

// a lightmap coordinate in the light atlas
static void R_DevoRT_AtlasUV( const float *lm, int page, float *out )
{
	if ( tr.worldInternalLightmapping ) {
		// (the lightmap atlas's coordinates already: the light atlas uses its grid)
		out[0] = lm[0];
		out[1] = lm[1];
		return;
	}
	const int cx = page % rtData.gridX, cy = page / rtData.gridX;
	out[0] = ( cx + Com_Clamp( 0.0f, 1.0f, lm[0] ) ) / rtData.gridX;
	out[1] = ( cy + Com_Clamp( 0.0f, 1.0f, lm[1] ) ) / rtData.gridY;
}

static void R_DevoRT_AddTri( std::vector<rtBuildTri> &out, const rtCorner &ca, const rtCorner &cb, const rtCorner &cc,
	int surface, const rtLook &look )
{
	const float *a = ca.xyz, *b = cb.xyz, *c = cc.xyz;
	rtBuildTri t;
	VectorCopy( a, t.v[0] );
	VectorCopy( b, t.v[1] );
	VectorCopy( c, t.v[2] );
	// (a triangle with no area can't be hit, and only slows the search)
	vec3_t e1, e2, n;
	VectorSubtract( b, a, e1 );
	VectorSubtract( c, a, e2 );
	CrossProduct( e1, e2, n );
	if ( VectorLengthSquared( n ) < 1e-6f )
		return;
	ClearBounds( t.mins, t.maxs );
	for ( int i = 0; i < 3; i++ )
		AddPointToBounds( t.v[i], t.mins, t.maxs );
	VectorAdd( t.mins, t.maxs, t.centre );
	VectorScale( t.centre, 0.5f, t.centre );
	t.surface = surface;

	Com_Memset( &t.shade, 0, sizeof( t.shade ) );
	VectorCopy( look.albedo, t.shade.albedo );
	if ( look.page >= 0 && rtData.light ) {
		R_DevoRT_AtlasUV( ca.lm, look.page, &t.shade.uv01[0] );
		R_DevoRT_AtlasUV( cb.lm, look.page, &t.shade.uv01[2] );
		R_DevoRT_AtlasUV( cc.lm, look.page, t.shade.uv2 );
	} else {
		// lit by its corners: their colours' average
		t.shade.vertexLit = 1.0f;
		for ( int k = 0; k < 3; k++ ) {
			const byte *col = k == 0 ? ca.colour : k == 1 ? cb.colour : cc.colour;
			for ( int ch = 0; ch < 3; ch++ )
				t.shade.extra[ch] += ( col ? col[ch] / 255.0f : 0.5f ) / 3.0f;
		}
	}
	VectorCopy( look.glow, t.shade.glow );
	out.push_back( t );
}

// whether a stage gives off light of its own: a glow stage, or one added on top of what
// is behind it (the usual way of a light strip or a glowing screen)
static bool R_DevoRT_Emits( const shaderStage_t *st )
{
	return st->glow || ( st->stateBits & GLS_DSTBLEND_BITS ) == GLS_DSTBLEND_ONE;
}

// how a surface looks: its texture's average colour, its glow, its lightmap page
static void R_DevoRT_Look( const msurface_t *surf, rtLook &look )
{
	const shader_t *sh = surf->shader;
	VectorSet( look.albedo, 0.5f, 0.5f, 0.5f );
	VectorClear( look.glow );
	look.page = ( sh->lightmapIndex[0] >= 0 ) ? sh->lightmapIndex[0] : -1;
	bool haveAlbedo = false;
	for ( int i = 0; i < MAX_SHADER_STAGES && sh->stages[i] && sh->stages[i]->active; i++ ) {
		const shaderStage_t *st = sh->stages[i];
		const image_t *img = st->bundle[0].image[0];
		if ( !img || st->bundle[0].isLightmap || !img->devoHasAverage )
			continue;
		if ( R_DevoRT_Emits( st ) ) {
			// (its average: the strips and the dark between them, as a soft reflection
			// blends them - the strips' own colour over the whole panel shone as a white block)
			VectorAdd( look.glow, img->devoAverage, look.glow );
		} else if ( !haveAlbedo ) {
			VectorCopy( img->devoAverage, look.albedo );
			haveAlbedo = true;
		}
	}
	// (a see-through surface that only glows has no colour of its own to light)
	if ( !haveAlbedo && sh->sort > SS_OPAQUE )
		VectorClear( look.albedo );
	// (when the renderer packs the pages into one lightmap atlas, every surface's page is
	// that atlas: its coordinates say where in it)
	if ( look.page >= 0 && tr.worldInternalLightmapping )
		look.page = 0;
}

// whether a surface stops reflected rays: solid and drawn, or see-through but glowing
static qboolean R_DevoRT_Solid( const msurface_t *surf )
{
	const shader_t *sh = surf->shader;
	if ( !sh || sh->isSky || ( sh->surfaceFlags & ( SURF_NODRAW | SURF_SKY ) ) )
		return qfalse;
	// see-through: glass, water and effects let the rays pass - unless they glow (a glowing
	// field, a light beam): what shows of them in a reflection is their light
	if ( sh->sort > SS_OPAQUE ) {
		for ( int i = 0; i < MAX_SHADER_STAGES && sh->stages[i] && sh->stages[i]->active; i++ )
			if ( R_DevoRT_Emits( sh->stages[i] ) )
				return qtrue;
		return qfalse;
	}
	return qtrue;
}

static void R_DevoRT_Collect( const world_t *w, std::vector<rtBuildTri> &out )
{
	const bmodel_t *bm = &w->bmodels[0];	// the world itself, not doors or lifts
	for ( int s = 0; s < bm->numSurfaces; s++ ) {
		const msurface_t *surf = bm->firstSurface + s;
		if ( !surf->data || !R_DevoRT_Solid( surf ) )
			continue;
		const int surface = (int)( surf - w->surfaces );
		rtLook look;
		R_DevoRT_Look( surf, look );
		switch ( *surf->data ) {
		case SF_FACE: {
			const srfSurfaceFace_t *f = (const srfSurfaceFace_t *)surf->data;
			const int *idx = (const int *)( (const byte *)f + f->ofsIndices );
			for ( int i = 0; i + 2 < f->numIndices; i += 3 ) {
				if ( idx[i] >= f->numPoints || idx[i + 1] >= f->numPoints || idx[i + 2] >= f->numPoints )
					continue;
				rtCorner k[3];
				for ( int j = 0; j < 3; j++ ) {
					const float *pt = f->points[idx[i + j]];
					k[j].xyz = pt;
					k[j].lm = pt + VERTEX_LM;
					k[j].colour = (const byte *)( pt + VERTEX_COLOR );
				}
				R_DevoRT_AddTri( out, k[0], k[1], k[2], surface, look );
			}
			break;
		}
		case SF_GRID: {
			// curved surfaces: their grid of points, two triangles per square
			const srfGridMesh_t *g = (const srfGridMesh_t *)surf->data;
			for ( int y = 0; y + 1 < g->height; y++ ) {
				for ( int x = 0; x + 1 < g->width; x++ ) {
					const srfVert_t *q[4] = { &g->verts[y * g->width + x], &g->verts[y * g->width + x + 1],
						&g->verts[( y + 1 ) * g->width + x], &g->verts[( y + 1 ) * g->width + x + 1] };
					rtCorner k[4];
					for ( int j = 0; j < 4; j++ ) {
						k[j].xyz = q[j]->xyz;
						k[j].lm = q[j]->lightmap[0];
						k[j].colour = q[j]->color[0];
					}
					R_DevoRT_AddTri( out, k[0], k[2], k[1], surface, look );
					R_DevoRT_AddTri( out, k[1], k[2], k[3], surface, look );
				}
			}
			break;
		}
		case SF_TRIANGLES: {
			// map models turned into the map's own geometry
			const srfTriangles_t *t = (const srfTriangles_t *)surf->data;
			for ( int i = 0; i + 2 < t->numIndexes; i += 3 ) {
				if ( t->indexes[i] >= t->numVerts || t->indexes[i + 1] >= t->numVerts || t->indexes[i + 2] >= t->numVerts )
					continue;
				rtCorner k[3];
				for ( int j = 0; j < 3; j++ ) {
					const srfVert_t *v = &t->verts[t->indexes[i + j]];
					k[j].xyz = v->xyz;
					k[j].lm = v->lightmap[0];
					k[j].colour = v->color[0];
				}
				R_DevoRT_AddTri( out, k[0], k[1], k[2], surface, look );
			}
			break;
		}
		default:
			break;
		}
	}
}

/*
=============
Building the tree

Each box is split where the two halves cost the rays least: the surface of each half's
box times its number of triangles (a ray is about as likely to enter a box as its
surface is big). The triangles are sorted into 12 slices along the box's longest side
by their centres, and each of the 11 borders between slices is tried.
=============
*/

#define RT_LEAF_TRIS	4
#define RT_BINS			12

static float R_DevoRT_Area( const vec3_t mins, const vec3_t maxs )
{
	const float x = maxs[0] - mins[0], y = maxs[1] - mins[1], z = maxs[2] - mins[2];
	return ( x < 0.0f || y < 0.0f || z < 0.0f ) ? 0.0f : 2.0f * ( x * y + y * z + z * x );
}

static void R_DevoRT_Build( std::vector<rtBuildTri> &tris, int first, int count, int nodeIndex, int depth )
{
	vec3_t mins, maxs, cmins, cmaxs;
	ClearBounds( mins, maxs );
	ClearBounds( cmins, cmaxs );
	for ( int i = first; i < first + count; i++ ) {
		AddPointToBounds( tris[i].mins, mins, maxs );
		AddPointToBounds( tris[i].maxs, mins, maxs );
		AddPointToBounds( tris[i].centre, cmins, cmaxs );
	}
	rtNode &node = rtData.nodes[nodeIndex];
	VectorCopy( mins, node.mins );
	VectorCopy( maxs, node.maxs );

	// the longest side of the box the centres span
	int axis = 0;
	for ( int a = 1; a < 3; a++ )
		if ( cmaxs[a] - cmins[a] > cmaxs[axis] - cmins[axis] )
			axis = a;
	const float extent = cmaxs[axis] - cmins[axis];

	// few enough triangles, all centres in one spot, or the tree deep enough: a leaf
	if ( count <= RT_LEAF_TRIS || extent < 1e-4f || depth >= 48 ) {
		node.first = first;
		node.count = count;
		return;
	}

	int binCount[RT_BINS] = { 0 };
	vec3_t binMins[RT_BINS], binMaxs[RT_BINS];
	for ( int b = 0; b < RT_BINS; b++ )
		ClearBounds( binMins[b], binMaxs[b] );
	const float scale = RT_BINS / extent;
	for ( int i = first; i < first + count; i++ ) {
		const int b = Q_min( RT_BINS - 1, (int)( ( tris[i].centre[axis] - cmins[axis] ) * scale ) );
		binCount[b]++;
		AddPointToBounds( tris[i].mins, binMins[b], binMaxs[b] );
		AddPointToBounds( tris[i].maxs, binMins[b], binMaxs[b] );
	}

	// the cost of the left side up to each border, then the right side from it
	float leftArea[RT_BINS - 1];
	int leftCount[RT_BINS - 1];
	vec3_t lmins, lmaxs;
	ClearBounds( lmins, lmaxs );
	int n = 0;
	for ( int b = 0; b < RT_BINS - 1; b++ ) {
		n += binCount[b];
		if ( binCount[b] ) {
			AddPointToBounds( binMins[b], lmins, lmaxs );
			AddPointToBounds( binMaxs[b], lmins, lmaxs );
		}
		leftCount[b] = n;
		leftArea[b] = R_DevoRT_Area( lmins, lmaxs );
	}
	float bestCost = 1e30f;
	int bestBorder = -1;
	vec3_t rmins, rmaxs;
	ClearBounds( rmins, rmaxs );
	n = 0;
	for ( int b = RT_BINS - 1; b > 0; b-- ) {
		n += binCount[b];
		if ( binCount[b] ) {
			AddPointToBounds( binMins[b], rmins, rmaxs );
			AddPointToBounds( binMaxs[b], rmins, rmaxs );
		}
		if ( leftCount[b - 1] == 0 || n == 0 )
			continue;
		const float cost = leftArea[b - 1] * leftCount[b - 1] + R_DevoRT_Area( rmins, rmaxs ) * n;
		if ( cost < bestCost ) {
			bestCost = cost;
			bestBorder = b;
		}
	}

	int mid;
	if ( bestBorder < 0 ) {
		// (no border parts them: halve them in order along the axis)
		std::sort( tris.begin() + first, tris.begin() + first + count,
			[axis]( const rtBuildTri &a, const rtBuildTri &b ) { return a.centre[axis] < b.centre[axis]; } );
		mid = first + count / 2;
	} else {
		const float border = cmins[axis] + bestBorder / scale;
		mid = (int)( std::partition( tris.begin() + first, tris.begin() + first + count,
			[axis, border]( const rtBuildTri &t ) { return t.centre[axis] < border; } ) - tris.begin() );
		if ( mid == first || mid == first + count )
			mid = first + count / 2;
	}

	// the two children sit next to each other: the shader finds the second after the first
	const int left = (int)rtData.nodes.size();
	rtData.nodes.resize( rtData.nodes.size() + 2 );
	rtData.nodes[nodeIndex].first = left;
	rtData.nodes[nodeIndex].count = 0;
	R_DevoRT_Build( tris, first, mid - first, left, depth + 1 );
	R_DevoRT_Build( tris, mid, first + count - mid, left + 1, depth + 1 );
}

/*
=============
R_DevoRT_SetBakedLight

Called while DevoGI hands its bake to the renderer (tr_devogi.cpp): the full bake's
pages (RGB, pageSize square each), kept at half their size - at most 512 - until the
map's surfaces are made.
=============
*/
void R_DevoRT_SetBakedLight( const byte *rgb, int numPages, int pageSize )
{
	rtData.baked.clear();
	rtData.bakedPages = rtData.bakedSize = 0;
	if ( !r_devoRT || !r_devoRT->integer || !rgb || numPages <= 0 || pageSize <= 0 )
		return;
	int f = 1;
	while ( pageSize / f > 512 )
		f *= 2;
	const int hs = pageSize / f;
	rtData.baked.resize( (size_t)numPages * hs * hs * 3 );
	for ( int p = 0; p < numPages; p++ ) {
		const byte *src = rgb + (size_t)p * pageSize * pageSize * 3;
		byte *dst = &rtData.baked[(size_t)p * hs * hs * 3];
		for ( int y = 0; y < hs; y++ ) {
			for ( int x = 0; x < hs; x++ ) {
				int sum[3] = { 0, 0, 0 };
				for ( int sy = 0; sy < f; sy++ )
					for ( int sx = 0; sx < f; sx++ )
						for ( int c = 0; c < 3; c++ )
							sum[c] += src[( (size_t)( y * f + sy ) * pageSize + x * f + sx ) * 3 + c];
				for ( int c = 0; c < 3; c++ )
					dst[( y * hs + x ) * 3 + c] = (byte)( sum[c] / ( f * f ) );
			}
		}
	}
	rtData.bakedPages = numPages;
	rtData.bakedSize = hs;
}

// the light atlas: the kept pages side by side in one picture, on the lightmap atlas's grid
static void R_DevoRT_MakeLightAtlas( void )
{
	rtData.light = NULL;
	const int n = rtData.bakedPages, hs = rtData.bakedSize;
	if ( n <= 0 || hs <= 0 )
		return;
	if ( tr.worldInternalLightmapping ) {
		rtData.gridX = tr.lightmapsPerAtlasSide[0];
		rtData.gridY = tr.lightmapsPerAtlasSide[1];
	} else {
		rtData.gridX = 1;
		while ( rtData.gridX * rtData.gridX < n )
			rtData.gridX *= 2;
		rtData.gridY = ( n + rtData.gridX - 1 ) / rtData.gridX;
	}
	if ( rtData.gridX * rtData.gridY < n ) {
		ri.Printf( PRINT_WARNING, "DevoJK rays: %d light pages do not fit the %dx%d lightmap grid, reflections are lit flat\n",
			n, rtData.gridX, rtData.gridY );
		return;
	}
	// (smaller still, every 2nd, 4th... pixel, until the atlas fits in one texture)
	int step = 1;
	while ( ( rtData.gridX * hs / step > glConfig.maxTextureSize || rtData.gridY * hs / step > glConfig.maxTextureSize ) && hs / step > 16 )
		step *= 2;
	const int cs = hs / step;	// one page's size in the atlas
	const int W = rtData.gridX * cs, H = rtData.gridY * cs;
	std::vector<byte> pic( (size_t)W * H * 4, 0 );
	for ( int p = 0; p < n; p++ ) {
		const int ox = ( p % rtData.gridX ) * cs, oy = ( p / rtData.gridX ) * cs;
		const byte *src = &rtData.baked[(size_t)p * hs * hs * 3];
		for ( int y = 0; y < cs; y++ ) {
			for ( int x = 0; x < cs; x++ ) {
				byte *d = &pic[( (size_t)( oy + y ) * W + ox + x ) * 4];
				const byte *sp = &src[( (size_t)y * step * hs + x * step ) * 3];
				d[0] = sp[0];
				d[1] = sp[1];
				d[2] = sp[2];
				d[3] = 255;
			}
		}
	}
	rtData.light = R_CreateImage( "*devoRTLight", pic.data(), W, H,
		IMGFLAG_CLAMPTOEDGE | IMGFLAG_NO_COMPRESSION | IMGFLAG_NOLIGHTSCALE | IMGFLAG_NOSCALE, 0, 0 );
}

/*
=============
R_DevoRT_BuildWorld

Called while a map loads (RE_LoadWorldMap_Actual), once its surfaces are made.
=============
*/
void R_DevoRT_BuildWorld( const world_t *w )
{
	rtGlass.stale = qtrue;	// (every map load, rays on or off: see vk_devo_rt_glass_set)
	rtData.nodes.clear();
	rtData.tris.clear();
	rtData.shades.clear();
	rtData.world = NULL;
	rtData.light = NULL;
	if ( !r_devoRT || !r_devoRT->integer || !w || !w->bmodels ) {
		rtData.baked.clear();
		return;
	}

	// the light first: the triangles find their places in it
	R_DevoRT_MakeLightAtlas();
	rtData.baked.clear();
	rtData.baked.shrink_to_fit();
	rtData.bakedPages = rtData.bakedSize = 0;

	const int start = ri.Milliseconds();
	std::vector<rtBuildTri> build;
	R_DevoRT_Collect( w, build );
	if ( build.empty() )
		return;

	rtData.nodes.reserve( build.size() );
	rtData.nodes.resize( 1 );
	R_DevoRT_Build( build, 0, (int)build.size(), 0, 0 );

	rtData.tris.resize( build.size() );
	rtData.shades.resize( build.size() );
	for ( size_t i = 0; i < build.size(); i++ ) {
		rtData.shades[i] = build[i].shade;
		rtTri &t = rtData.tris[i];
		VectorCopy( build[i].v[0], t.v0 );
		t.surface = build[i].surface;
		VectorSubtract( build[i].v[1], build[i].v[0], t.e1 );
		VectorSubtract( build[i].v[2], build[i].v[0], t.e2 );
		t.e1[3] = t.e2[3] = 0.0f;
	}
	rtData.world = w;
	rtData.loads++;
	ri.Printf( PRINT_ALL, "DevoJK rays: %d triangles, %d boxes, built in %d ms%s\n",
		(int)rtData.tris.size(), (int)rtData.nodes.size(), ri.Milliseconds() - start,
		rtData.light ? va( ", light %dx%d", rtData.light->width, rtData.light->height ) : ", no baked light" );
}

/*
=============
On the GPU

One buffer holds the boxes, the triangles, then how they look; the trace pass reads them
through three storage buffer bindings of one descriptor set (set 3 of the reflections'
pipeline layout), and the light atlas as an image of its own (set 4).
=============
*/

VkDescriptorSetLayout vk_devo_rt_set_layout( void )
{
	if ( !rtGpu.setLayout ) {
		VkDescriptorSetLayoutBinding b[3];
		Com_Memset( b, 0, sizeof( b ) );
		for ( int i = 0; i < 3; i++ ) {
			b[i].binding = i;
			b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			b[i].descriptorCount = 1;
			b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		}
		VkDescriptorSetLayoutCreateInfo info;
		Com_Memset( &info, 0, sizeof( info ) );
		info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		info.bindingCount = 3;
		info.pBindings = b;
		VK_CHECK( qvkCreateDescriptorSetLayout( vk.device, &info, NULL, &rtGpu.setLayout ) );
	}
	return rtGpu.setLayout;
}

static void vk_devo_rt_free_buffer( void )
{
	if ( rtGpu.buffer ) {
		vk_wait_idle();
		qvkDestroyBuffer( vk.device, rtGpu.buffer, NULL );
		qvkFreeMemory( vk.device, rtGpu.memory, NULL );
	}
	rtGpu.buffer = VK_NULL_HANDLE;
	rtGpu.memory = VK_NULL_HANDLE;
	rtGpu.world = NULL;
}

void vk_devo_rt_destroy( void )
{
	vk_devo_rt_free_buffer();
	vk_devo_rt_models_destroy();
	vk_devo_rt_glass_destroy();
	if ( rtGpu.pool )
		qvkDestroyDescriptorPool( vk.device, rtGpu.pool, NULL );
	if ( rtGpu.setLayout )
		qvkDestroyDescriptorSetLayout( vk.device, rtGpu.setLayout, NULL );
	Com_Memset( &rtGpu, 0, sizeof( rtGpu ) );
}

/*
=============
vk_devo_rt_ready

Whether the rays can be followed this frame; puts this map's tree on the GPU the first
time. Outside any render pass (from vk_ssr_capture).
=============
*/
qboolean vk_devo_rt_ready( void )
{
	if ( !r_devoRT || !r_devoRT->integer || !rtData.world || rtData.world != tr.world || rtData.tris.empty() )
		return qfalse;
	// (a map change keeps the GPU objects - only vid_restart frees them - so the buffer
	// may still hold the last map: rebuilt when the build count differs)
	if ( rtGpu.world == rtData.world && rtGpu.loads == rtData.loads && rtGpu.set )
		return qtrue;

	// (the last map's buffer may still be read by frames on their way: once per map, so
	// waiting for them costs nothing)
	if ( rtGpu.buffer )
		qvkDeviceWaitIdle( vk.device );
	vk_devo_rt_free_buffer();

	// (the triangles start where the GPU allows a buffer binding to start)
	const VkDeviceSize align = Q_max( (VkDeviceSize)16, (VkDeviceSize)vk.storage_alignment );
	const VkDeviceSize nodeBytes = rtData.nodes.size() * sizeof( rtNode );
	const VkDeviceSize triOffset = ( nodeBytes + align - 1 ) / align * align;
	const VkDeviceSize triBytes = rtData.tris.size() * sizeof( rtTri );
	const VkDeviceSize shadeOffset = ( triOffset + triBytes + align - 1 ) / align * align;
	const VkDeviceSize shadeBytes = rtData.shades.size() * sizeof( rtShade );

	VkBufferCreateInfo bi;
	Com_Memset( &bi, 0, sizeof( bi ) );
	bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bi.size = shadeOffset + shadeBytes;
	bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VK_CHECK( qvkCreateBuffer( vk.device, &bi, NULL, &rtGpu.buffer ) );
	VkMemoryRequirements req;
	qvkGetBufferMemoryRequirements( vk.device, rtGpu.buffer, &req );
	VkMemoryAllocateInfo alloc;
	Com_Memset( &alloc, 0, sizeof( alloc ) );
	alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	alloc.allocationSize = req.size;
	// (written once from here; on the built-in graphics this is the same memory anyway)
	alloc.memoryTypeIndex = vk_find_memory_type( req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT );
	VK_CHECK( qvkAllocateMemory( vk.device, &alloc, NULL, &rtGpu.memory ) );
	VK_CHECK( qvkBindBufferMemory( vk.device, rtGpu.buffer, rtGpu.memory, 0 ) );
	void *p;
	VK_CHECK( qvkMapMemory( vk.device, rtGpu.memory, 0, VK_WHOLE_SIZE, 0, &p ) );
	Com_Memcpy( p, rtData.nodes.data(), (size_t)nodeBytes );
	Com_Memcpy( (byte *)p + triOffset, rtData.tris.data(), (size_t)triBytes );
	Com_Memcpy( (byte *)p + shadeOffset, rtData.shades.data(), (size_t)shadeBytes );
	qvkUnmapMemory( vk.device, rtGpu.memory );

	if ( !rtGpu.pool ) {
		VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 };
		VkDescriptorPoolCreateInfo pi;
		Com_Memset( &pi, 0, sizeof( pi ) );
		pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		pi.maxSets = 1;
		pi.poolSizeCount = 1;
		pi.pPoolSizes = &size;
		VK_CHECK( qvkCreateDescriptorPool( vk.device, &pi, NULL, &rtGpu.pool ) );
		VkDescriptorSetLayout layout = vk_devo_rt_set_layout();
		VkDescriptorSetAllocateInfo sa;
		Com_Memset( &sa, 0, sizeof( sa ) );
		sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		sa.descriptorPool = rtGpu.pool;
		sa.descriptorSetCount = 1;
		sa.pSetLayouts = &layout;
		VK_CHECK( qvkAllocateDescriptorSets( vk.device, &sa, &rtGpu.set ) );
	}
	VkDescriptorBufferInfo info[3];
	info[0].buffer = rtGpu.buffer;	info[0].offset = 0;				info[0].range = nodeBytes;
	info[1].buffer = rtGpu.buffer;	info[1].offset = triOffset;		info[1].range = triBytes;
	info[2].buffer = rtGpu.buffer;	info[2].offset = shadeOffset;	info[2].range = shadeBytes;
	VkWriteDescriptorSet w[3];
	Com_Memset( w, 0, sizeof( w ) );
	for ( int i = 0; i < 3; i++ ) {
		w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w[i].dstSet = rtGpu.set;
		w[i].dstBinding = i;
		w[i].descriptorCount = 1;
		w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		w[i].pBufferInfo = &info[i];
	}
	qvkUpdateDescriptorSets( vk.device, 3, w, 0, NULL );
	Com_Memcpy( rtGpu.info, info, sizeof( info ) );
	rtGpu.world = rtData.world;
	rtGpu.loads = rtData.loads;
	return qtrue;
}

VkDescriptorSet vk_devo_rt_set( void )
{
	return rtGpu.set;
}

/*
=============
The moving models

Players and NPCs aren't in the tree (it is made once, when the map loads). Each frame
they go to the GPU as standing capsules - a line from the feet to the head and a
radius - with the colour they would show: a plain grey, lit by the light the game
works out for them. A ray that meets one sees that colour where the model is off the
screen or hidden; where it is in the picture, the shader takes the picture itself.

Every frame has its own slice of the buffer (frames on their way to the screen still
read theirs), chosen by a dynamic offset (set 5 of the reflections' pipeline layout).
=============
*/

#define RT_MAX_MODELS	32
#define RT_MODEL_VEC4S	3		// the line's bottom + radius, its top, the colour

static struct {
	VkBuffer				buffer;
	VkDeviceMemory			memory;
	byte					*ptr;
	VkDescriptorPool		pool;
	VkDescriptorSet			set;
	uint32_t				stride;	// one frame's slice
} rtModels;

static void vk_devo_rt_models_destroy( void )
{
	if ( rtModels.buffer ) {
		qvkUnmapMemory( vk.device, rtModels.memory );
		qvkDestroyBuffer( vk.device, rtModels.buffer, NULL );
		qvkFreeMemory( vk.device, rtModels.memory, NULL );
	}
	if ( rtModels.pool )
		qvkDestroyDescriptorPool( vk.device, rtModels.pool, NULL );
	Com_Memset( &rtModels, 0, sizeof( rtModels ) );
}

static qboolean vk_devo_rt_models_create( void )
{
	if ( rtModels.set )
		return qtrue;
	const uint32_t align = Q_max( 16u, (uint32_t)vk.storage_alignment );
	const uint32_t bytes = 16 + RT_MAX_MODELS * RT_MODEL_VEC4S * 16;
	rtModels.stride = ( bytes + align - 1 ) / align * align;

	VkBufferCreateInfo bi;
	Com_Memset( &bi, 0, sizeof( bi ) );
	bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bi.size = (VkDeviceSize)rtModels.stride * NUM_COMMAND_BUFFERS;
	bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VK_CHECK( qvkCreateBuffer( vk.device, &bi, NULL, &rtModels.buffer ) );
	VkMemoryRequirements req;
	qvkGetBufferMemoryRequirements( vk.device, rtModels.buffer, &req );
	VkMemoryAllocateInfo alloc;
	Com_Memset( &alloc, 0, sizeof( alloc ) );
	alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	alloc.allocationSize = req.size;
	alloc.memoryTypeIndex = vk_find_memory_type( req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT );
	VK_CHECK( qvkAllocateMemory( vk.device, &alloc, NULL, &rtModels.memory ) );
	VK_CHECK( qvkBindBufferMemory( vk.device, rtModels.buffer, rtModels.memory, 0 ) );
	void *p;
	VK_CHECK( qvkMapMemory( vk.device, rtModels.memory, 0, VK_WHOLE_SIZE, 0, &p ) );
	rtModels.ptr = (byte *)p;
	Com_Memset( rtModels.ptr, 0, (size_t)bi.size );

	VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1 };
	VkDescriptorPoolCreateInfo pi;
	Com_Memset( &pi, 0, sizeof( pi ) );
	pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	pi.maxSets = 1;
	pi.poolSizeCount = 1;
	pi.pPoolSizes = &size;
	VK_CHECK( qvkCreateDescriptorPool( vk.device, &pi, NULL, &rtModels.pool ) );
	VkDescriptorSetAllocateInfo sa;
	Com_Memset( &sa, 0, sizeof( sa ) );
	sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	sa.descriptorPool = rtModels.pool;
	sa.descriptorSetCount = 1;
	sa.pSetLayouts = &vk.set_layout_storage;
	VK_CHECK( qvkAllocateDescriptorSets( vk.device, &sa, &rtModels.set ) );

	VkDescriptorBufferInfo info;
	info.buffer = rtModels.buffer;
	info.offset = 0;
	info.range = rtModels.stride;
	VkWriteDescriptorSet w;
	Com_Memset( &w, 0, sizeof( w ) );
	w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	w.dstSet = rtModels.set;
	w.dstBinding = 0;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
	w.pBufferInfo = &info;
	qvkUpdateDescriptorSets( vk.device, 1, &w, 0, NULL );
	return qtrue;
}

// whether an entity is a player or NPC the reflections should show (not the first-person
// weapon, nor the own model in first person, which only mirrors draw)
static qboolean R_DevoRT_IsModel( const trRefEntity_t *ent )
{
	const refEntity_t *e = &ent->e;
	return e->reType == RT_MODEL && e->ghoul2 != NULL
		&& !( e->renderfx & ( RF_FIRST_PERSON | RF_DEPTHHACK | RF_THIRD_PERSON ) ) ? qtrue : qfalse;
}

/*
=============
vk_devo_rt_models

This frame's players and NPCs, nearest first, into this frame's slice; gives the set and
the slice's offset. Outside any render pass (from vk_ssr_capture).
=============
*/
VkDescriptorSet vk_devo_rt_models( uint32_t *offset )
{
	*offset = 0;
	if ( !vk_devo_rt_models_create() )
		return VK_NULL_HANDLE;
	*offset = vk.cmd_index * rtModels.stride;
	float *out = (float *)( rtModels.ptr + *offset );

	// the nearest ones, when there are more than fit
	int order[MAX_REFENTITIES];
	float dist[MAX_REFENTITIES];
	int n = 0;
	for ( int i = 0; i < backEnd.refdef.num_entities && n < MAX_REFENTITIES; i++ ) {
		const trRefEntity_t *ent = &backEnd.refdef.entities[i];
		if ( !R_DevoRT_IsModel( ent ) )
			continue;
		dist[n] = Distance( ent->e.origin, backEnd.viewParms.ori.origin );
		order[n++] = i;
	}
	for ( int i = 1; i < n; i++ ) {
		const int o = order[i];
		const float d = dist[i];
		int j = i - 1;
		for ( ; j >= 0 && dist[j] > d; j-- ) {
			order[j + 1] = order[j];
			dist[j + 1] = dist[j];
		}
		order[j + 1] = o;
		dist[j + 1] = d;
	}
	const int count = Q_min( n, RT_MAX_MODELS );

	out[0] = (float)count;
	out[1] = out[2] = out[3] = 0.0f;
	for ( int i = 0; i < count; i++ ) {
		const trRefEntity_t *ent = &backEnd.refdef.entities[order[i]];
		const float scale = ent->e.modelScale[2] > 0.0f ? ent->e.modelScale[2] : 1.0f;
		float *m = out + 4 + i * RT_MODEL_VEC4S * 4;
		// (a player's origin is about the middle of the body: the feet 24 below, the head
		// 40 above, as the game's own box around a player)
		m[0] = ent->e.origin[0];
		m[1] = ent->e.origin[1];
		m[2] = ent->e.origin[2] - 24.0f * scale + 14.0f * scale;
		m[3] = 14.0f * scale;
		m[4] = ent->e.origin[0];
		m[5] = ent->e.origin[1];
		m[6] = ent->e.origin[2] + 40.0f * scale - 14.0f * scale;
		m[7] = 0.0f;
		// grey clothing lit as the game lights the model: all of the light around it and
		// half of the light from its main direction (the side a reflection sees is lit
		// only in part)
		for ( int c = 0; c < 3; c++ ) {
			const float light = ent->lightingCalculated
				? ( ent->ambientLight[c] + 0.5f * ent->directedLight[c] ) / 255.0f : 0.6f;
			m[8 + c] = 0.35f * light;
		}
		m[11] = 0.0f;
	}
	return rtModels.set;
}

/*
=============
Glass

Glass isn't in the depth image the reflections' pass works from, so it shoots its own
ray while it is drawn (gen_frag, the glass part). It reads the same tree, triangles and
light atlas, plus the shrunk picture of the last frame, through one set of its own: set
13 of the main pipeline layout (VK_DESC_DEVO_SSR_PICTURE). Until the rays are ready -
or with them off - that set holds stand-ins and glass shows the cubemap.
=============
*/


VkDescriptorSetLayout vk_devo_rt_glass_layout( void )
{
	if ( !rtGlass.layout ) {
		VkDescriptorSetLayoutBinding b[5];
		Com_Memset( b, 0, sizeof( b ) );
		for ( int i = 0; i < 5; i++ ) {
			b[i].binding = i;
			b[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			b[i].descriptorCount = 1;
			b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
		}
		VkDescriptorSetLayoutCreateInfo info;
		Com_Memset( &info, 0, sizeof( info ) );
		info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		info.bindingCount = 5;
		info.pBindings = b;
		VK_CHECK( qvkCreateDescriptorSetLayout( vk.device, &info, NULL, &rtGlass.layout ) );
	}
	return rtGlass.layout;
}

// writes the five places of one of the glass sets
static void vk_devo_rt_glass_write( VkDescriptorSet set, const VkDescriptorBufferInfo *buffers, VkImageView light, VkImageView picture )
{
	Vk_Sampler_Def def;
	Com_Memset( &def, 0, sizeof( def ) );
	def.address_mode = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	def.gl_mag_filter = GL_LINEAR;
	def.gl_min_filter = GL_LINEAR;
	def.noAnisotropy = qtrue;
	VkDescriptorImageInfo images[2];
	for ( int i = 0; i < 2; i++ ) {
		images[i].sampler = vk_find_sampler( &def );
		images[i].imageView = i == 0 ? light : picture;
		images[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}
	VkWriteDescriptorSet w[5];
	Com_Memset( w, 0, sizeof( w ) );
	for ( int i = 0; i < 5; i++ ) {
		w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		w[i].dstSet = set;
		w[i].dstBinding = i;
		w[i].descriptorCount = 1;
		if ( i < 3 ) {
			w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
			w[i].pBufferInfo = &buffers[i];
		} else {
			w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
			w[i].pImageInfo = &images[i - 3];
		}
	}
	qvkUpdateDescriptorSets( vk.device, 5, w, 0, NULL );
}

static void vk_devo_rt_glass_create( void )
{
	if ( rtGlass.pool )
		return;
	VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6 }, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 } };
	VkDescriptorPoolCreateInfo pi;
	Com_Memset( &pi, 0, sizeof( pi ) );
	pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	pi.maxSets = 2;
	pi.poolSizeCount = 2;
	pi.pPoolSizes = sizes;
	VK_CHECK( qvkCreateDescriptorPool( vk.device, &pi, NULL, &rtGlass.pool ) );
	VkDescriptorSetLayout layouts[2] = { vk_devo_rt_glass_layout(), vk_devo_rt_glass_layout() };
	VkDescriptorSet sets[2];
	VkDescriptorSetAllocateInfo sa;
	Com_Memset( &sa, 0, sizeof( sa ) );
	sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	sa.descriptorPool = rtGlass.pool;
	sa.descriptorSetCount = 2;
	sa.pSetLayouts = layouts;
	VK_CHECK( qvkAllocateDescriptorSets( vk.device, &sa, sets ) );
	rtGlass.set = sets[0];
	rtGlass.dummy = sets[1];

	// the stand-ins: a small empty buffer and the white image
	VkBufferCreateInfo bi;
	Com_Memset( &bi, 0, sizeof( bi ) );
	bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bi.size = 256;
	bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VK_CHECK( qvkCreateBuffer( vk.device, &bi, NULL, &rtGlass.dummyBuffer ) );
	VkMemoryRequirements req;
	qvkGetBufferMemoryRequirements( vk.device, rtGlass.dummyBuffer, &req );
	VkMemoryAllocateInfo alloc;
	Com_Memset( &alloc, 0, sizeof( alloc ) );
	alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	alloc.allocationSize = req.size;
	alloc.memoryTypeIndex = vk_find_memory_type( req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT );
	VK_CHECK( qvkAllocateMemory( vk.device, &alloc, NULL, &rtGlass.dummyMemory ) );
	VK_CHECK( qvkBindBufferMemory( vk.device, rtGlass.dummyBuffer, rtGlass.dummyMemory, 0 ) );
	VkDescriptorBufferInfo buffers[3];
	for ( int i = 0; i < 3; i++ ) {
		buffers[i].buffer = rtGlass.dummyBuffer;
		buffers[i].offset = 0;
		buffers[i].range = VK_WHOLE_SIZE;
	}
	vk_devo_rt_glass_write( rtGlass.dummy, buffers, tr.whiteImage->view, tr.whiteImage->view );
	vk_devo_rt_glass_write( rtGlass.set, buffers, tr.whiteImage->view, tr.whiteImage->view );
	rtGlass.loads = 0;
}

static void vk_devo_rt_glass_destroy( void )
{
	if ( rtGlass.dummyBuffer ) {
		qvkDestroyBuffer( vk.device, rtGlass.dummyBuffer, NULL );
		qvkFreeMemory( vk.device, rtGlass.dummyMemory, NULL );
	}
	if ( rtGlass.pool )
		qvkDestroyDescriptorPool( vk.device, rtGlass.pool, NULL );
	if ( rtGlass.layout )
		qvkDestroyDescriptorSetLayout( vk.device, rtGlass.layout, NULL );
	Com_Memset( &rtGlass, 0, sizeof( rtGlass ) );
}

/*
=============
vk_devo_rt_glass_set

The set glass reads this frame: the rays' data once they are on the GPU for this map,
stand-ins until then. While recording a frame, outside any render pass is not needed
(only a descriptor set is written, and only after the GPU has finished every frame).
=============
*/
VkDescriptorSet vk_devo_rt_glass_set( void )
{
	vk_devo_rt_glass_create();
	if ( rtGlass.stale ) {
		// (the stand-ins point at the last map's white image: written again, and the rays'
		// set with them below)
		qvkDeviceWaitIdle( vk.device );
		VkDescriptorBufferInfo buffers[3];
		for ( int i = 0; i < 3; i++ ) {
			buffers[i].buffer = rtGlass.dummyBuffer;
			buffers[i].offset = 0;
			buffers[i].range = VK_WHOLE_SIZE;
		}
		vk_devo_rt_glass_write( rtGlass.dummy, buffers, tr.whiteImage->view, tr.whiteImage->view );
		rtGlass.loads = 0;
		rtGlass.stale = qfalse;
	}
	if ( !vk.ssrActive || !vk.ssr.color_image_view || !rtGpu.set || rtGpu.world != tr.world || rtGpu.loads != rtData.loads )
		return rtGlass.dummy;
	const VkImageView light = rtData.light ? rtData.light->view : tr.whiteImage->view;
	if ( rtGlass.loads != rtGpu.loads || rtGlass.picture != vk.ssr.color_image_view || rtGlass.light != light ) {
		// (frames on their way may still read the set: once per map, so waiting costs nothing)
		qvkDeviceWaitIdle( vk.device );
		vk_devo_rt_glass_write( rtGlass.set, rtGpu.info, light, vk.ssr.color_image_view );
		rtGlass.loads = rtGpu.loads;
		rtGlass.picture = vk.ssr.color_image_view;
		rtGlass.light = light;
	}
	return rtGlass.set;
}

// the light atlas (white where there is none: then every surface is lit by its corners)
VkDescriptorSet vk_devo_rt_light_set( void )
{
	return rtData.light ? rtData.light->descriptor_set : tr.whiteImage->descriptor_set;
}
