/*
===========================================================================
DevoJK - DevoGI and DevoLights
Baked global illumination and relighting for Jedi Academy maps

Hello! This file gives old Quake 3 / Jedi Academy maps new, high resolution
lighting, without touching the map files themselves. It is the engine-free
core of the bake: the DevoJK renderer runs it while a map loads, and the
DevoQ3Map2 compiler runs exactly the same code with "-devogi" to bake ahead
of time. See devogi_core.h for how it talks to the outside world.
Please read, share and modify it freely (GPLv2).

---------------------------------------------------------------------------
The big picture
---------------------------------------------------------------------------

A compiled map (.bsp) stores its lighting in "lightmaps": small 128x128
images, one texel per ~16 game units, that the map compiler (q3map2) baked
from the map's lights. They are low resolution and have blocky shadows,
and the lights themselves are thrown away by the compiler.

On the first load of a map we:

  1. Find the map's light sources again (DevoLights, at the bottom of this
     file): lamp shaders with q3map_surfacelight, glowing lamp textures
     whose light entities the compiler removed, the sun from the sky
     shader, and any light entities still in the BSP.
  2. Build a ray tracer over the map's triangles (a BVH).
  3. Give every lightmap texel, at 2x/4x/8x the original resolution, a
     position and normal in the world. Texels that ended up inside walls
     are pushed back out into the room.
  4. Measure how bright each kind of lamp has to be, so the level keeps the
     mood its designers gave it: the old lightmap is the reference.
  5. Trace direct light with soft shadows from every lamp and the sun.
  6. Trace bounced light (global illumination) for several bounces.
  7. Match the overall exposure to the original level, write the new
     lightmaps and also re-light vertex-lit models and vertex colours.
  8. Also save the same light split for real-time lighting: bounce-only
     lightmaps, a grid of light probes for models, and the lamps merged
     into fixtures with their calibrated strength (see "Splitting the
     light for real-time use").
  9. Hand back the result; the host saves it as maps/<name>_HI_GI.DAT or _LO_GI.DAT, so later
     loads skip all of this. The cache is rebuilt automatically when the
     BSP, its shaders or any bake setting changes.

The renderer then uses the new lightmaps exactly like the old ones, so
there is no runtime cost at all. The split in step 8 is for a renderer that
draws direct light live with soft shadows and only takes the bounce light
from the bake.

Ideas inspired by Berk Emre Saribas' Panko-Renderer (MIT) and by q3map2's
own light code; the implementation here is written for the Q3 BSP format.

This file is part of DevoJK by Devoted, licensed under GPLv2.
===========================================================================
*/

#include "devogi_core.h"
#include "devogi_gpu.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

/*
===========================================================================
Engine-free basics

The bake was born inside the renderer and uses a handful of the engine's
little helpers and the BSP file layout. They are repeated here, written to
behave exactly like the engine's own (q_shared.c, qfiles.h), so this file
compiles on its own in the renderer and in the map compiler alike.
Everything sits in an anonymous namespace so it never clashes with the
host's versions of the same names.
===========================================================================
*/

namespace {

typedef unsigned char byte;
const bool qtrue = true, qfalse = false;

#define Q_min( x, y ) ( ( x ) < ( y ) ? ( x ) : ( y ) )
#define Q_max( x, y ) ( ( x ) > ( y ) ? ( x ) : ( y ) )
#define DEG2RAD( a ) ( ( ( a ) * 3.14159265358979323846f ) / 180.0f )

#define MAX_QPATH		64
#define MAX_KEY			32
#define DG_MAX_TOKEN	1024

inline float Com_Clamp( float min, float max, float value ) {
	return value < min ? min : ( value > max ? max : value );
}
inline int Com_Clampi( int min, int max, int value ) {
	return value < min ? min : ( value > max ? max : value );
}

// numbers in shader scripts are floats (atof itself gives a double)
inline float dg_atof( const char *s ) {
	return (float)strtod( s, NULL );
}
#define atof dg_atof

// BSP files are little-endian, like every PC the game runs on
inline int LittleLong( int l ) { return l; }
inline float LittleFloat( float f ) { return f; }

inline int Q_stricmpn( const char *s1, const char *s2, int n ) {
	if ( !s1 ) return s2 ? -1 : 0;
	if ( !s2 ) return 1;
	for ( ; n > 0; n--, s1++, s2++ ) {
		int c1 = (unsigned char)*s1, c2 = (unsigned char)*s2;
		if ( c1 >= 'a' && c1 <= 'z' ) c1 -= 'a' - 'A';
		if ( c2 >= 'a' && c2 <= 'z' ) c2 -= 'a' - 'A';
		if ( c1 != c2 ) return c1 < c2 ? -1 : 1;
		if ( !c1 ) return 0;
	}
	return 0;
}
inline int Q_stricmp( const char *s1, const char *s2 ) {
	return Q_stricmpn( s1, s2, 99999 );
}

inline void Q_strncpyz( char *dest, const char *src, int destsize ) {
	if ( !dest || destsize < 1 )
		return;
	strncpy( dest, src ? src : "", destsize - 1 );
	dest[destsize - 1] = 0;
}

void Com_sprintf( char *dest, int size, const char *fmt, ... ) {
	va_list ap;
	va_start( ap, fmt );
	vsnprintf( dest, size, fmt, ap );
	va_end( ap );
	dest[size - 1] = 0;
}

// "textures/foo/bar.tga" -> "textures/foo/bar" (same rules as the engine)
void COM_StripExtension( const char *in, char *out, int destsize ) {
	const char *dot = strrchr( in, '.' ), *slash;
	if ( dot && ( !( slash = strrchr( in, '/' ) ) || slash < dot ) )
		destsize = ( destsize < dot - in + 1 ? destsize : (int)( dot - in + 1 ) );
	if ( in == out && destsize > 1 )
		out[destsize - 1] = '\0';
	else
		Q_strncpyz( out, in, destsize );
}

// "maps/ffa3.bsp" -> "ffa3.bsp"
char *COM_SkipPath( char *pathname ) {
	char *last = pathname;
	while ( *pathname ) {
		if ( *pathname == '/' )
			last = pathname + 1;
		pathname++;
	}
	return last;
}

/*
The engine's tokenizer, token for token: skips spaces and // and block comments,
handles "quoted strings", and with allowLineBreaks = false stops at the end of
the line (returning an empty token). The token buffer is per thread, so shader
parsing is safe even if someone calls it from worker threads.
*/
const char *SkipWhitespace( const char *data, bool *hasNewLines ) {
	int c;
	while ( ( c = *(const unsigned char *)data ) <= ' ' ) {
		if ( !c )
			return NULL;
		if ( c == '\n' )
			*hasNewLines = true;
		data++;
	}
	return data;
}

char *COM_ParseExt( const char **data_p, bool allowLineBreaks ) {
	static thread_local char token[DG_MAX_TOKEN];
	int c = 0, len = 0;
	bool hasNewLines = false;
	const char *data = *data_p;
	token[0] = 0;
	if ( !data ) {
		*data_p = NULL;
		return token;
	}
	while ( 1 ) {
		data = SkipWhitespace( data, &hasNewLines );
		if ( !data ) {
			*data_p = NULL;
			return token;
		}
		if ( hasNewLines && !allowLineBreaks ) {
			*data_p = data;
			return token;
		}
		c = *data;
		if ( c == '/' && data[1] == '/' ) {
			data += 2;
			while ( *data && *data != '\n' )
				data++;
		} else if ( c == '/' && data[1] == '*' ) {
			data += 2;
			while ( *data && ( *data != '*' || data[1] != '/' ) )
				data++;
			if ( *data )
				data += 2;
		} else {
			break;
		}
	}
	if ( c == '\"' ) {
		data++;
		while ( 1 ) {
			c = *data++;
			if ( c == '\"' || !c ) {
				token[len] = 0;
				*data_p = data;
				return token;
			}
			if ( len < DG_MAX_TOKEN - 1 )
				token[len++] = (char)c;
		}
	}
	do {
		if ( len < DG_MAX_TOKEN - 1 )
			token[len++] = (char)c;
		data++;
		c = *data;
	} while ( c > 32 );
	token[len] = 0;
	*data_p = data;
	return token;
}

// ---- the Q3 / JA BSP layout (qfiles.h) ----

struct lump_t {
	int		fileofs, filelen;
};

#define LUMP_ENTITIES		0
#define LUMP_SHADERS		1
#define LUMP_MODELS			7
#define LUMP_DRAWVERTS		10
#define LUMP_DRAWINDEXES	11
#define LUMP_SURFACES		13
#define LUMP_LIGHTMAPS		14
#define LUMP_LIGHTGRID		15
#define LUMP_LIGHTARRAY		17
#define LUMP_PLANES		2
#define LUMP_NODES		3
#define LUMP_LEAFS		4
#define LUMP_VISIBILITY		16
#define HEADER_LUMPS		18

struct dheader_t {
	int		ident;
	int		version;
	lump_t	lumps[HEADER_LUMPS];
};

struct dmodel_t {
	float	mins[3], maxs[3];
	int		firstSurface, numSurfaces;
	int		firstBrush, numBrushes;
};

struct dshader_t {
	char	shader[MAX_QPATH];
	int		surfaceFlags;
	int		contentFlags;
};

#define MAXLIGHTMAPS		4
#define LS_LSNONE			0xff
#define LIGHTMAP_BY_VERTEX	-3

struct mapVert_t {
	float	xyz[3];
	float	st[2];
	float	lightmap[MAXLIGHTMAPS][2];
	float	normal[3];
	byte	color[MAXLIGHTMAPS][4];
};

enum { MST_BAD, MST_PLANAR, MST_PATCH, MST_TRIANGLE_SOUP, MST_FLARE };

struct dsurface_t {
	int		shaderNum;
	int		fogNum;
	int		surfaceType;
	int		firstVert;
	int		numVerts;
	int		firstIndex;
	int		numIndexes;
	byte	lightmapStyles[MAXLIGHTMAPS], vertexStyles[MAXLIGHTMAPS];
	int		lightmapNum[MAXLIGHTMAPS];
	int		lightmapX[MAXLIGHTMAPS], lightmapY[MAXLIGHTMAPS];
	int		lightmapWidth, lightmapHeight;
	float	lightmapOrigin[3];
	float	lightmapVecs[3][3];
	int		patchWidth;
	int		patchHeight;
};

static_assert( sizeof( mapVert_t ) == 80, "mapVert_t must match the BSP file" );
// the BSP's light grid (the guesser reads it, see gi_guess_lights): one sample per
// grid point in LUMP_LIGHTGRID, LUMP_LIGHTARRAY holds each point's sample index
struct dgrid_t {
	byte	ambientLight[MAXLIGHTMAPS][3];
	byte	directLight[MAXLIGHTMAPS][3];
	byte	styles[MAXLIGHTMAPS];		// LS_LSNONE in slot 0: the point is inside a wall
	byte	latLong[2];
};
static_assert( sizeof( dgrid_t ) == 30, "dgrid_t must match the BSP file" );
static_assert( sizeof( dsurface_t ) == 148, "dsurface_t must match the BSP file" );

// surface and content flags (surfaceflags.h)
#define SURF_SKY				0x00002000u
#define SURF_NODRAW				0x00200000u
#define CONTENTS_LAVA			0x00000002u
#define CONTENTS_WATER			0x00000004u
#define CONTENTS_FOG			0x00000008u
#define CONTENTS_SLIME			0x00020000u
#define CONTENTS_TRANSLUCENT	0x80000000u

} // namespace


#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

// Bump this whenever the bake changes in a way that should invalidate old bake files.
#define DEVOGI_VERSION		56
// how far short of a flare its shadow rays stop (see devoLight_t::clearance)
#define DEVOGI_FLARE_CLEARANCE	32.0f
// the size of a flare's light (see devoLight_t::softRadius)
#define DEVOGI_FLARE_SOFT		16.0f

#define DEVOGI_BSP_LM_SIZE	128			// lightmap page size stored in every Q3/JA BSP
#define DEVOGI_LM_SIZE		gi_lmSize	// page size we are baking right now (128 * scale)
#define DEVOGI_PATCH_STEPS	16			// how finely curved patches are cut into triangles
#define DEVOGI_RAY_TMIN		1.5f		// hits closer than this are ignored, so a curved
										// surface does not shadow itself between its facets
#define DEVOGI_INF			1e30f

static int gi_lmSize = DEVOGI_BSP_LM_SIZE;

// New style-0 vertex colours (rgba per BSP draw vertex), filled by the bake and handed
// back in dgResult::vertexColors (the renderer copies them into the map data).
static std::vector<byte> gi_vertexColors;
// High spec's light of the vertex-lit map models: all but the sun (RGB per draw vertex),
// traced from each vertex - see dgResult::vertexLamps
static std::vector<byte> gi_vertexLamps;

/*
===========================================================================
Settings and host

The settings of the bake in progress (copied in by DG_Bake / DG_ExtractLights)
and the host that prints, loads images and finds shader text for us.
===========================================================================
*/

static dgSettings		g_set;
static const dgHost		*g_host;

void DG_SetHost( const dgHost *host ) {
	g_host = host;
}

static void dg_print( const char *fmt, ... ) {
	char buf[1024];
	va_list ap;
	va_start( ap, fmt );
	vsnprintf( buf, sizeof( buf ), fmt, ap );
	va_end( ap );
	if ( g_host && g_host->print )
		g_host->print( buf );
}

static int dg_ms( void ) {
	return ( g_host && g_host->milliseconds ) ? g_host->milliseconds() : 0;
}

/*
Every image the current map's light extraction and bake read, by name without
extension (lower case): written into the bake (see DG_MaterialsChanged), so a texture
pack that later replaces one of them is noticed. Cleared by DG_ExtractLights.
*/
static std::mutex						gi_usedImagesLock;
static std::unordered_set<std::string>	gi_usedImages;

static std::string dg_image_key( const char *name ) {
	std::string k = name ? name : "";
	for ( char &c : k ) {
		c = ( c >= 'A' && c <= 'Z' ) ? (char)( c - 'A' + 'a' ) : ( c == '\\' ? '/' : c );
	}
	const size_t dot = k.find_last_of( '.' ), slash = k.find_last_of( '/' );
	if ( dot != std::string::npos && ( slash == std::string::npos || dot > slash ) )
		k.resize( dot );
	return k;
}

static void dg_load_image( const char *name, byte **pic, int *w, int *h ) {
	*pic = NULL;
	*w = *h = 0;
	if ( name && name[0] ) {
		std::lock_guard<std::mutex> lock( gi_usedImagesLock );
		gi_usedImages.insert( dg_image_key( name ) );
	}
	if ( g_host && g_host->loadImage && !g_host->loadImage( name, pic, w, h ) )
		*pic = NULL;
}

static void dg_free_image( byte *pic ) {
	if ( pic && g_host && g_host->freeImage )
		g_host->freeImage( pic );
}

/*
===========================================================================
Small math helpers

A tiny vector type so the bake reads naturally (a + b, v * s). Nothing
fancy: three floats and the usual operations.
===========================================================================
*/

struct gvec3 {
	float x, y, z;
	gvec3() : x(0), y(0), z(0) {}
	gvec3( float a, float b, float c ) : x(a), y(b), z(c) {}
	explicit gvec3( const float *v ) : x(v[0]), y(v[1]), z(v[2]) {}
	gvec3 operator+( const gvec3 &o ) const { return gvec3( x + o.x, y + o.y, z + o.z ); }
	gvec3 operator-( const gvec3 &o ) const { return gvec3( x - o.x, y - o.y, z - o.z ); }
	gvec3 operator*( float s ) const { return gvec3( x * s, y * s, z * s ); }
	gvec3 operator*( const gvec3 &o ) const { return gvec3( x * o.x, y * o.y, z * o.z ); }
	gvec3 &operator+=( const gvec3 &o ) { x += o.x; y += o.y; z += o.z; return *this; }
	float operator[]( int i ) const { return i == 0 ? x : ( i == 1 ? y : z ); }
};

static inline float gdot( const gvec3 &a, const gvec3 &b ) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline gvec3 gcross( const gvec3 &a, const gvec3 &b ) { return gvec3( a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x ); }
static inline gvec3 gnorm( const gvec3 &a ) { float l = sqrtf( gdot( a, a ) ); return l > 1e-12f ? a * ( 1.0f / l ) : gvec3( 0, 0, 1 ); }
static inline gvec3 gmin( const gvec3 &a, const gvec3 &b ) { return gvec3( Q_min( a.x, b.x ), Q_min( a.y, b.y ), Q_min( a.z, b.z ) ); }
static inline gvec3 gmax( const gvec3 &a, const gvec3 &b ) { return gvec3( Q_max( a.x, b.x ), Q_max( a.y, b.y ), Q_max( a.z, b.z ) ); }

// perceived brightness of a colour (Rec. 709 weights)
static inline float gi_luma( const gvec3 &c ) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

// a clearly coloured light (red, blue, green...), not a white or warm-white one: its
// weakest colour channel is under half its strongest. High spec draws these live in
// full instead of baking them (see DG_FixtureColored)
static inline bool gi_is_colored( float r, float g, float b ) {
	const float hi = Q_max( r, Q_max( g, b ) ), lo = Q_min( r, Q_min( g, b ) );
	return hi > 0 && lo < hi * 0.5f;
}

// Stable random numbers: every texel seeds its own sequence from its index, so baking the
// same map twice gives exactly the same picture (no shimmering between rebakes).
static inline uint32_t gi_hash( uint32_t x ) {
	x ^= x >> 16; x *= 0x7feb352dU;
	x ^= x >> 15; x *= 0x846ca68bU;
	x ^= x >> 16;
	return x;
}

static inline float gi_rand( uint32_t &state ) {
	state = gi_hash( state + 0x9e3779b9U );
	return ( state >> 8 ) * ( 1.0f / 16777216.0f );
}

// two directions perpendicular to n (and to each other): a little coordinate frame on a surface
static void gi_basis( const gvec3 &n, gvec3 &t, gvec3 &b ) {
	if ( fabsf( n.z ) < 0.999f )
		t = gnorm( gcross( gvec3( 0, 0, 1 ), n ) );
	else
		t = gnorm( gcross( gvec3( 1, 0, 0 ), n ) );
	b = gcross( n, t );
}

// 64-bit FNV-1a hash, used for cache keys
/*
A point on the sun's disc, for soft sun shadows: (jx, jy) in -0.5..0.5 is spread
evenly over a round disc (Shirley's concentric mapping) about 1 degree across - the
real sun is 0.53 degrees, a little more keeps distant shadow edges smooth.
*/
static inline void gi_sun_disc( float jx, float jy, float &dx, float &dy ) {
	const float a = jx * 2.0f, b = jy * 2.0f;	// -1..1
	float r, phi;
	if ( a == 0.0f && b == 0.0f ) { dx = dy = 0.0f; return; }
	if ( fabsf( a ) > fabsf( b ) ) { r = a; phi = 0.78539816f * ( b / a ); }
	else { r = b; phi = 1.57079633f - 0.78539816f * ( a / b ); }
	// radians: half of 1 degree, as in the beta 0.0.1 release (5 degrees blurred the sun
	// falling through a square roof opening into a soft blob instead of a clean square)
	const float radius = 0.0087f;
	dx = r * cosf( phi ) * radius;
	dy = r * sinf( phi ) * radius;
}

static uint64_t gi_fnv( uint64_t h, const void *data, size_t len ) {
	const byte *p = (const byte *)data;
	for ( size_t i = 0; i < len; i++ ) {
		h ^= p[i];
		h *= 1099511628211ULL;
	}
	return h;
}

/*
===========================================================================
DevoLights data

The map's light sources, filled by R_DevoLights_Extract when a map starts
loading. Both the bake and the live preview (r_devoLights) use them.

Every light belongs to a "group": all patches of one lamp shader share a
group, all light entities share one, and the sun has its own. The bake
measures one brightness per group (see "Calibration" below), so e.g. all
"desert/light_yellow" lamps get the same, well matched strength.
===========================================================================
*/

struct devoLight_t {
	gvec3	origin;
	gvec3	normal;		// which way the glowing surface faces (zero for point lights)
	gvec3	color;		// colour, brightest channel = 1
	float	photons;	// strength, in q3map2's units
	float	radius;		// distance where it fades out
	float	size;		// edge length of the glowing patch (0 for point lights)
	int		shader;		// emitting shader, -1 for light entities
	int		group;		// calibration group (see above)
	bool	declared = false;	// its shader says how bright it is (q3map_surfacelight)
	// how far short of it its shadow rays stop: a flare's light sits inside the glowing
	// thing it belongs to (a crystal, a lamp's glass), which must not hide it
	float	clearance = 0;
	// a flare's light has a little size (its glow): its shadows are crisp where they
	// start and soften the further they fall, as a real lamp's (0: a true point)
	float	softRadius = 0;
	// a soft core (squared, game units): the light eases off near it instead of
	// shooting up - a fire reaches far without blinding right by the flame
	float	core2 = 0;
	// the glowing patch's real shape, for its shadow rays: a rectangle on the
	// surface (a long thin strip stays long and thin). halfU 0: not known, use size
	gvec3	rectCentre;
	gvec3	axisU, axisV;
	float	halfU = 0, halfV = 0;
	bool	masked = false;			// a lit spot of a glow mask (see giGlowMask)
	bool	fixedStrength = false;	// stays out of the calibration (see gi_calibrate)
};

static std::vector<devoLight_t>	gi_lights;
static bool						gi_hasSun;
static gvec3					gi_sunDir;			// pointing towards the sun
static gvec3					gi_sunColor;
static float					gi_sunIntensity;
static int						gi_numGroups = 2;	// shaders + light entities + sun
static int						gi_entityGroup = 0;
static int						gi_sunGroup = 1;
static int						gi_fireGroup = 2;	// glowing effects (fx_runner), see DG_ExtractLights
// the map's own shaders come first; shader numbers from here on are the lamp models'
// (gi_model_lamps)
static int						gi_numMapShaders = 0;
static char						gi_lightsMap[MAX_QPATH];
static std::vector<std::string>	gi_groupNames;
static std::vector<float>		gi_emitScale;		// per shader: how much brighter than the sky it glows (q3map_surfacelight)
static std::vector<std::string>	gi_emitTexture;		// per shader: the texture a big unlit surface glows with ("" = none)		// readable name per group, for the bake log
static uint64_t					gi_lightsHash;		// changes whenever the light sources change

/*
===========================================================================
Geometry: the map as triangles

We read the BSP's draw surfaces (flat faces, triangle soups from models,
and curved Bezier patches) into one big triangle list that the ray tracer
uses. Every triangle remembers which surface it came from.
===========================================================================
*/

struct giVert {
	gvec3	xyz;
	gvec3	normal;
	float	st[2];					// texture coordinates (where a glowing texture is sampled)
	float	lm[MAXLIGHTMAPS][2];	// lightmap coordinates, per light style slot (0..1 across a page)
	float	color[MAXLIGHTMAPS][3];	// q3map2's baked vertex colours, per light style slot
	int		bspVert;				// the BSP draw vertex it is (-1: made here, e.g. a patch point)
};

struct giTri {
	gvec3	v0, e1, e2;		// corner and two edges, ready for ray intersection
	gvec3	n;				// facing direction (unit length)
	int		surf;			// BSP surface it belongs to
	int		vert[3];		// its corners in giScene::verts
};

struct giSurf {
	int		shader;
	int		lightmapNum[MAXLIGHTMAPS];		// lightmap page per style slot (or a LIGHTMAP_* code)
	int		lightmapStyle[MAXLIGHTMAPS];	// light style in each slot (0 = always on, 255 = unused)
	bool	occluder;						// does it block light?
	bool	sky;
};

struct giShader {
	int		surfaceFlags;
	int		contentFlags;
	gvec3	albedo;		// how much light the surface reflects, per colour channel
	// a big unlit surface (a fake sky box, a large light panel): it shines with its own
	// texture, pixel by pixel - brighter pixels give more light (see gi_emit_radiance)
	int					emitW = 0, emitH = 0;
	std::vector<gvec3>	emit;
};

struct giBVHNode {
	gvec3	mins, maxs;
	int		left;		// first child node, or first triangle for a leaf
	int		count;		// triangles in a leaf, 0 for inner nodes
};

struct giScene {
	std::vector<giVert>		verts;
	std::vector<giTri>		tris;
	std::vector<giSurf>		surfs;
	std::vector<giShader>	shaders;
	std::vector<giBVHNode>	nodes;
	std::vector<int>		triIndex;
};

// evaluates one 3x3 block of a Q3 Bezier patch at (u, v)
static giVert gi_patch_eval( const giVert *c[9], float u, float v ) {
	float bu[3] = { ( 1 - u ) * ( 1 - u ), 2 * u * ( 1 - u ), u * u };
	float bv[3] = { ( 1 - v ) * ( 1 - v ), 2 * v * ( 1 - v ), v * v };
	giVert out;
	memset( &out, 0, sizeof( out ) );
	for ( int j = 0; j < 3; j++ ) {
		for ( int i = 0; i < 3; i++ ) {
			const giVert *p = c[j * 3 + i];
			float w = bu[i] * bv[j];
			out.xyz += p->xyz * w;
			out.normal += p->normal * w;
			out.st[0] += p->st[0] * w;
			out.st[1] += p->st[1] * w;
			for ( int s = 0; s < MAXLIGHTMAPS; s++ ) {
				out.lm[s][0] += p->lm[s][0] * w;
				out.lm[s][1] += p->lm[s][1] * w;
				out.color[s][0] += p->color[s][0] * w;
				out.color[s][1] += p->color[s][1] * w;
				out.color[s][2] += p->color[s][2] * w;
			}
		}
	}
	out.normal = gnorm( out.normal );
	out.bspVert = -1;
	return out;
}

static void gi_add_tri( giScene &scene, int surf, int a, int b, int c ) {
	giTri t;
	t.v0 = scene.verts[a].xyz;
	t.e1 = scene.verts[b].xyz - t.v0;
	t.e2 = scene.verts[c].xyz - t.v0;
	gvec3 n = gcross( t.e1, t.e2 );
	if ( gdot( n, n ) < 1e-8f )
		return;	// zero-area sliver: skip
	t.n = gnorm( n );
	// Q3 faces are wound clockwise, so the cross product points *into* the surface.
	// We simply make the face normal agree with the BSP's own vertex normals.
	const gvec3 vn = scene.verts[a].normal + scene.verts[b].normal + scene.verts[c].normal;
	if ( gdot( t.n, vn ) < 0 )
		t.n = t.n * -1.0f;
	t.surf = surf;
	t.vert[0] = a; t.vert[1] = b; t.vert[2] = c;
	scene.tris.push_back( t );
}

static void gi_load_vert( giVert &out, const mapVert_t &in ) {
	out.xyz = gvec3( LittleFloat( in.xyz[0] ), LittleFloat( in.xyz[1] ), LittleFloat( in.xyz[2] ) );
	out.normal = gnorm( gvec3( LittleFloat( in.normal[0] ), LittleFloat( in.normal[1] ), LittleFloat( in.normal[2] ) ) );
	out.st[0] = LittleFloat( in.st[0] );
	out.st[1] = LittleFloat( in.st[1] );
	for ( int s = 0; s < MAXLIGHTMAPS; s++ ) {
		out.lm[s][0] = LittleFloat( in.lightmap[s][0] );
		out.lm[s][1] = LittleFloat( in.lightmap[s][1] );
		out.color[s][0] = in.color[s][0];
		out.color[s][1] = in.color[s][1];
		out.color[s][2] = in.color[s][2];
	}
}

/*
Smooth shading. Round walls and pillars in old maps are usually flat brush faces
standing in a circle, and each face has one flat normal - so light falls on
every face a step brighter or darker than the next, in visible stripes. q3map2
can smooth this ("phong" shading); here it is done for every map: where flat
faces meet at less than 40 degrees, the corners they share get the average
normal of those faces (weighted by area), and light runs in a smooth gradient
across them. Real corners stay sharp. Patches and models keep their own smooth
normals, which the BSP already has.
*/
static void gi_smooth_normals( giScene &scene, const dsurface_t *in, int numSurfs ) {
	const float cosLimit = 0.766f;	// cos( 40 degrees )
	const size_t nv = scene.verts.size();

	// the flat face each vertex of a planar surface belongs to
	std::vector<int> vertTri( nv, -1 );
	for ( size_t t = 0; t < scene.tris.size(); t++ ) {
		const giTri &tri = scene.tris[t];
		if ( LittleLong( in[tri.surf].surfaceType ) != MST_PLANAR || scene.surfs[tri.surf].sky )
			continue;
		for ( int k = 0; k < 3; k++ )
			if ( vertTri[tri.vert[k]] < 0 )
				vertTri[tri.vert[k]] = (int)t;
	}

	// every triangle corner, found by its position (to an eighth of a unit)
	auto key = []( const gvec3 &p ) {
		const int64_t x = (int64_t)floorf( p.x * 8.0f + 0.5f ), y = (int64_t)floorf( p.y * 8.0f + 0.5f ), z = (int64_t)floorf( p.z * 8.0f + 0.5f );
		return (uint64_t)( x * 73856093LL ) ^ (uint64_t)( y * 19349663LL ) ^ (uint64_t)( z * 83492791LL );
	};
	std::unordered_map<uint64_t, std::vector<int>> corners;
	corners.reserve( scene.tris.size() * 2 );
	for ( size_t t = 0; t < scene.tris.size(); t++ ) {
		const giTri &tri = scene.tris[t];
		if ( LittleLong( in[tri.surf].surfaceType ) != MST_PLANAR || scene.surfs[tri.surf].sky )
			continue;
		for ( int k = 0; k < 3; k++ )
			corners[key( scene.verts[tri.vert[k]].xyz )].push_back( (int)t );
	}

	for ( size_t v = 0; v < nv; v++ ) {
		if ( vertTri[v] < 0 )
			continue;
		giVert &gv = scene.verts[v];
		const gvec3 own = scene.tris[vertTri[v]].n;
		if ( gdot( gv.normal, own ) < 0.999f )
			continue;	// already smoothed by the map compiler: keep it
		const auto it = corners.find( key( gv.xyz ) );
		if ( it == corners.end() )
			continue;
		gvec3 sum;
		for ( int t : it->second ) {
			const giTri &tri = scene.tris[t];
			if ( gdot( tri.n, own ) < cosLimit )
				continue;	// a real corner: stays sharp
			const gvec3 cr = gcross( tri.e1, tri.e2 );
			sum += tri.n * sqrtf( gdot( cr, cr ) );	// bigger faces count more
		}
		if ( gdot( sum, sum ) > 1e-8f )
			gv.normal = gnorm( sum );
	}


}

/*
Movers built around an "origin" (a func_train, a rotating door) are stored around
0 0 0 in the BSP and moved to their origin by the game. q3map2 lights them where
they stand (SetEntityOrigins), and so does the bake: per model number, the offset
of its surfaces.
*/
static std::vector<gvec3> gi_model_origins( const byte *fileBase, const dheader_t *header, int numModels ) {
	std::vector<gvec3> out( Q_max( 1, numModels ), gvec3() );
	const lump_t &le = header->lumps[LUMP_ENTITIES];
	if ( le.filelen <= 0 )
		return out;
	std::vector<char> text( (const char *)fileBase + le.fileofs, (const char *)fileBase + le.fileofs + le.filelen );
	text.push_back( 0 );
	const char *p = text.data();
	while ( 1 ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( token[0] != '{' )
			continue;
		int model = -1;
		float o[3] = { 0, 0, 0 };
		bool hasOrigin = false;
		while ( 1 ) {
			char key[MAX_KEY];
			token = COM_ParseExt( &p, qtrue );
			if ( !token[0] || token[0] == '}' )
				break;
			Q_strncpyz( key, token, sizeof( key ) );
			token = COM_ParseExt( &p, qtrue );
			if ( !token[0] )
				break;
			if ( !Q_stricmp( key, "model" ) && token[0] == '*' )
				model = atoi( token + 1 );
			else if ( !Q_stricmp( key, "origin" ) )
				hasOrigin = sscanf( token, "%f %f %f", &o[0], &o[1], &o[2] ) == 3;
		}
		if ( model > 0 && model < (int)out.size() && hasOrigin )
			out[model] = gvec3( o[0], o[1], o[2] );
	}
	return out;
}

static void gi_build_geometry( giScene &scene, const byte *fileBase, const dheader_t *header ) {
	const lump_t &ls = header->lumps[LUMP_SURFACES];
	const lump_t &lv = header->lumps[LUMP_DRAWVERTS];
	const lump_t &li = header->lumps[LUMP_DRAWINDEXES];

	const dsurface_t *in = (const dsurface_t *)( fileBase + ls.fileofs );
	const mapVert_t *dv = (const mapVert_t *)( fileBase + lv.fileofs );
	const int *indexes = (const int *)( fileBase + li.fileofs );
	const int numSurfs = ls.filelen / sizeof( dsurface_t );
	const int numVerts = lv.filelen / sizeof( mapVert_t );
	const int numIndexes = li.filelen / sizeof( int );

	scene.surfs.resize( numSurfs );

	// the world is model 0; doors, lifts and other movers are models 1 and up. Like
	// q3map2, only the world blocks light: a closed door must not leave the floor
	// under it and the faces inside its frame in the dark.
	int worldFirst = 0, worldCount = numSurfs;
	{
		const lump_t &lm = header->lumps[LUMP_MODELS];
		if ( lm.filelen >= (int)sizeof( dmodel_t ) ) {
			const dmodel_t *models = (const dmodel_t *)( fileBase + lm.fileofs );
			worldFirst = LittleLong( models[0].firstSurface );
			worldCount = LittleLong( models[0].numSurfaces );
		}
	}
	// where each surface's model stands (movers with an origin, see gi_model_origins)
	std::vector<gvec3> surfOffset( numSurfs, gvec3() );
	{
		const lump_t &lm = header->lumps[LUMP_MODELS];
		const int numModels = lm.filelen / (int)sizeof( dmodel_t );
		if ( numModels > 1 ) {
			const dmodel_t *models = (const dmodel_t *)( fileBase + lm.fileofs );
			const std::vector<gvec3> origins = gi_model_origins( fileBase, header, numModels );
			for ( int m = 1; m < numModels; m++ ) {
				const int first = LittleLong( models[m].firstSurface ), num = LittleLong( models[m].numSurfaces );
				for ( int s = first; s < first + num; s++ )
					if ( s >= 0 && s < numSurfs )
						surfOffset[s] = origins[m];
			}
		}
	}

	for ( int i = 0; i < numSurfs; i++ ) {
		const dsurface_t &s = in[i];
		giSurf &gs = scene.surfs[i];
		int shaderNum = LittleLong( s.shaderNum );
		if ( shaderNum < 0 || shaderNum >= (int)scene.shaders.size() )
			shaderNum = 0;
		gs.shader = shaderNum;
		for ( int k = 0; k < MAXLIGHTMAPS; k++ ) {
			gs.lightmapNum[k] = LittleLong( s.lightmapNum[k] );
			gs.lightmapStyle[k] = s.lightmapStyles[k];
		}
		const giShader &sh = scene.shaders[shaderNum];
		gs.sky = ( sh.surfaceFlags & SURF_SKY ) != 0;
		// water, fog, glass and other see-through surfaces let light pass
		gs.occluder = !( sh.surfaceFlags & SURF_NODRAW )
			&& !( sh.contentFlags & ( CONTENTS_WATER | CONTENTS_FOG | CONTENTS_TRANSLUCENT | CONTENTS_LAVA | CONTENTS_SLIME ) )
			&& i >= worldFirst && i < worldFirst + worldCount;	// movers don't block light

		const int type = LittleLong( s.surfaceType );
		const int firstVert = LittleLong( s.firstVert );
		const int nv = LittleLong( s.numVerts );
		if ( firstVert < 0 || nv <= 0 || firstVert + nv > numVerts )
			continue;

		if ( type == MST_PLANAR || type == MST_TRIANGLE_SOUP ) {
			// flat faces and model triangles: already triangles, just copy them
			const int firstIndex = LittleLong( s.firstIndex );
			const int ni = LittleLong( s.numIndexes );
			if ( firstIndex < 0 || firstIndex + ni > numIndexes )
				continue;
			const int base = (int)scene.verts.size();
			for ( int v = 0; v < nv; v++ ) {
				giVert gv;
				gi_load_vert( gv, dv[firstVert + v] );
				gv.xyz += surfOffset[i];
				gv.bspVert = firstVert + v;
				scene.verts.push_back( gv );
			}
			for ( int k = 0; k + 2 < ni; k += 3 ) {
				int a = LittleLong( indexes[firstIndex + k] );
				int b = LittleLong( indexes[firstIndex + k + 1] );
				int c = LittleLong( indexes[firstIndex + k + 2] );
				if ( a < 0 || b < 0 || c < 0 || a >= nv || b >= nv || c >= nv )
					continue;
				gi_add_tri( scene, i, base + a, base + b, base + c );
			}
		}
		else if ( type == MST_PATCH ) {
			// curved patches: a grid of control points, cut into small triangles here
			const int w = LittleLong( s.patchWidth );
			const int h = LittleLong( s.patchHeight );
			if ( w < 3 || h < 3 || w * h > nv || !( w & 1 ) || !( h & 1 ) )
				continue;
			std::vector<giVert> ctrl( w * h );
			for ( int v = 0; v < w * h; v++ ) {
				gi_load_vert( ctrl[v], dv[firstVert + v] );
				ctrl[v].xyz += surfOffset[i];
				ctrl[v].bspVert = -1;
			}

			const int steps = DEVOGI_PATCH_STEPS;
			for ( int py = 0; py + 2 < h; py += 2 ) {
				for ( int px = 0; px + 2 < w; px += 2 ) {
					const giVert *c[9];
					for ( int j = 0; j < 3; j++ )
						for ( int k = 0; k < 3; k++ )
							c[j * 3 + k] = &ctrl[( py + j ) * w + px + k];
					const int base = (int)scene.verts.size();
					for ( int j = 0; j <= steps; j++ )
						for ( int k = 0; k <= steps; k++ )
							scene.verts.push_back( gi_patch_eval( c, k / (float)steps, j / (float)steps ) );
					for ( int j = 0; j < steps; j++ ) {
						for ( int k = 0; k < steps; k++ ) {
							int v00 = base + j * ( steps + 1 ) + k;
							int v10 = v00 + 1;
							int v01 = v00 + steps + 1;
							int v11 = v01 + 1;
							gi_add_tri( scene, i, v00, v10, v11 );
							gi_add_tri( scene, i, v00, v11, v01 );
						}
					}
				}
			}
		}
		// flares and broken surfaces have no geometry
	}

	gi_smooth_normals( scene, in, numSurfs );
}

/*
===========================================================================
Ray tracer

A bounding volume hierarchy (BVH): triangles are sorted into nested boxes,
so a ray only has to test the few triangles in the boxes it passes through.
Built once per bake, then shared read-only by all worker threads.
===========================================================================
*/

static void gi_tri_bounds( const giTri &t, gvec3 &mins, gvec3 &maxs ) {
	gvec3 b = t.v0 + t.e1, c = t.v0 + t.e2;
	mins = gmin( t.v0, gmin( b, c ) );
	maxs = gmax( t.v0, gmax( b, c ) );
}

static void gi_build_bvh( giScene &scene ) {
	const int n = (int)scene.tris.size();
	scene.triIndex.resize( n );
	for ( int i = 0; i < n; i++ )
		scene.triIndex[i] = i;
	scene.nodes.clear();
	scene.nodes.reserve( n * 2 + 1 );
	if ( !n )
		return;

	std::vector<gvec3> centers( n ), tmins( n ), tmaxs( n );
	for ( int i = 0; i < n; i++ ) {
		gi_tri_bounds( scene.tris[i], tmins[i], tmaxs[i] );
		centers[i] = ( tmins[i] + tmaxs[i] ) * 0.5f;
	}

	struct buildItem { int node, first, count; };
	std::vector<buildItem> stack;
	scene.nodes.push_back( giBVHNode() );
	stack.push_back( { 0, 0, n } );

	// split every box (with the surface area heuristic, below) until at most 4 triangles remain
	while ( !stack.empty() ) {
		buildItem it = stack.back();
		stack.pop_back();

		gvec3 mins( DEVOGI_INF, DEVOGI_INF, DEVOGI_INF ), maxs( -DEVOGI_INF, -DEVOGI_INF, -DEVOGI_INF );
		gvec3 cmins = mins, cmaxs = maxs;
		for ( int i = it.first; i < it.first + it.count; i++ ) {
			int t = scene.triIndex[i];
			mins = gmin( mins, tmins[t] );
			maxs = gmax( maxs, tmaxs[t] );
			cmins = gmin( cmins, centers[t] );
			cmaxs = gmax( cmaxs, centers[t] );
		}
		giBVHNode &node = scene.nodes[it.node];
		node.mins = mins;
		node.maxs = maxs;

		if ( it.count <= 4 ) {
			node.left = it.first;
			node.count = it.count;
			continue;
		}

		/*
		Where to split: the surface area heuristic (SAH). A ray hits a box with a chance
		that grows with the box's surface area, so the best split keeps big boxes with
		few triangles and many triangles in small boxes. 16 candidate planes per axis
		are tried ("binning"); the cheapest wins. A tree built this way sends a ray
		through far fewer boxes than simply cutting the triangles in half.
		*/
		const int BINS = 16;
		int axis = -1, splitBin = -1;
		float bestCost = DEVOGI_INF;
		for ( int ax = 0; ax < 3; ax++ ) {
			const float lo = cmins[ax], hi = cmaxs[ax];
			if ( hi - lo < 1e-4f )
				continue;
			const float scale = BINS / ( hi - lo );
			gvec3 bmin[BINS], bmax[BINS];
			int bcount[BINS] = {};
			for ( int k = 0; k < BINS; k++ ) {
				bmin[k] = gvec3( DEVOGI_INF, DEVOGI_INF, DEVOGI_INF );
				bmax[k] = gvec3( -DEVOGI_INF, -DEVOGI_INF, -DEVOGI_INF );
			}
			for ( int i = it.first; i < it.first + it.count; i++ ) {
				const int t = scene.triIndex[i];
				const int k = Com_Clampi( 0, BINS - 1, (int)( ( centers[t][ax] - lo ) * scale ) );
				bcount[k]++;
				bmin[k] = gmin( bmin[k], tmins[t] );
				bmax[k] = gmax( bmax[k], tmaxs[t] );
			}
			// sweep from the right, then from the left: cost of every split plane
			auto area = []( const gvec3 &mn, const gvec3 &mx ) {
				const gvec3 e = mx - mn;
				return e.x < 0 ? 0.0f : e.x * e.y + e.y * e.z + e.z * e.x;
			};
			float rightArea[BINS];
			int rightCount[BINS];
			gvec3 rmn( DEVOGI_INF, DEVOGI_INF, DEVOGI_INF ), rmx( -DEVOGI_INF, -DEVOGI_INF, -DEVOGI_INF );
			int rc = 0;
			for ( int k = BINS - 1; k > 0; k-- ) {
				rc += bcount[k];
				rmn = gmin( rmn, bmin[k] );
				rmx = gmax( rmx, bmax[k] );
				rightArea[k] = area( rmn, rmx );
				rightCount[k] = rc;
			}
			gvec3 lmn( DEVOGI_INF, DEVOGI_INF, DEVOGI_INF ), lmx( -DEVOGI_INF, -DEVOGI_INF, -DEVOGI_INF );
			int lc = 0;
			for ( int k = 1; k < BINS; k++ ) {
				lc += bcount[k - 1];
				lmn = gmin( lmn, bmin[k - 1] );
				lmx = gmax( lmx, bmax[k - 1] );
				if ( !lc || !rightCount[k] )
					continue;
				const float cost = lc * area( lmn, lmx ) + rightCount[k] * rightArea[k];
				if ( cost < bestCost ) {
					bestCost = cost;
					axis = ax;
					splitBin = k;
				}
			}
		}

		int mid;
		if ( axis >= 0 ) {
			const float lo = cmins[axis], scale = BINS / ( cmaxs[axis] - cmins[axis] );
			mid = (int)( std::partition( scene.triIndex.begin() + it.first, scene.triIndex.begin() + it.first + it.count,
				[&]( int t ) { return Com_Clampi( 0, BINS - 1, (int)( ( centers[t][axis] - lo ) * scale ) ) < splitBin; } )
				- scene.triIndex.begin() );
		} else {
			mid = it.first;
		}
		if ( mid <= it.first || mid >= it.first + it.count ) {
			// no useful plane (all centres in one spot): cut the list in half
			gvec3 ext = cmaxs - cmins;
			axis = ( ext.x > ext.y && ext.x > ext.z ) ? 0 : ( ext.y > ext.z ? 1 : 2 );
			mid = it.first + it.count / 2;
			std::nth_element( scene.triIndex.begin() + it.first, scene.triIndex.begin() + mid,
				scene.triIndex.begin() + it.first + it.count,
				[&]( int a, int b ) { return centers[a][axis] < centers[b][axis]; } );
		}

		int left = (int)scene.nodes.size();
		scene.nodes.push_back( giBVHNode() );
		scene.nodes.push_back( giBVHNode() );
		scene.nodes[it.node].left = left;
		scene.nodes[it.node].count = 0;
		stack.push_back( { left, it.first, mid - it.first } );
		stack.push_back( { left + 1, mid, it.first + it.count - mid } );
	}
}

static inline bool gi_ray_box( const gvec3 &o, const gvec3 &inv, const gvec3 &mins, const gvec3 &maxs, float tmax ) {
	float t0 = 0, t1 = tmax;
	for ( int a = 0; a < 3; a++ ) {
		float tn = ( mins[a] - o[a] ) * inv[a];
		float tf = ( maxs[a] - o[a] ) * inv[a];
		if ( tn > tf ) std::swap( tn, tf );
		t0 = tn > t0 ? tn : t0;
		t1 = tf < t1 ? tf : t1;
		if ( t0 > t1 )
			return false;
	}
	return true;
}

struct giHit {
	float	t;		// distance along the ray
	int		tri;	// triangle that was hit
	float	u, v;	// where on that triangle (barycentric)
};

// Finds the nearest hit along a ray (or any hit, for shadow rays when anyHit is set).
// Triangles are two-sided, so we also find the back of walls - that is how we notice
// a point that sits inside geometry.
// how much farther a face seen from behind counts in gi_trace (and the GPU tracer),
// so a face that looks at the ray wins over a back face in the same spot
#define DEVOGI_BACKFACE_BIAS 0.25f

static bool gi_trace( const giScene &scene, const gvec3 &o, const gvec3 &d, float tmax, giHit &hit, bool anyHit, float tmin = 0.01f ) {
	if ( scene.nodes.empty() )
		return false;
	gvec3 inv( 1.0f / ( fabsf( d.x ) > 1e-9f ? d.x : 1e-9f ),
			   1.0f / ( fabsf( d.y ) > 1e-9f ? d.y : 1e-9f ),
			   1.0f / ( fabsf( d.z ) > 1e-9f ? d.z : 1e-9f ) );
	hit.t = tmax;
	hit.tri = -1;
	float bestScore = tmax;	// distance of the best hit so far, back faces pushed back a little

	int stack[64];
	int sp = 0;
	stack[sp++] = 0;
	while ( sp ) {
		const giBVHNode &node = scene.nodes[stack[--sp]];
		if ( !gi_ray_box( o, inv, node.mins, node.maxs, bestScore ) )
			continue;
		if ( node.count ) {
			for ( int i = node.left; i < node.left + node.count; i++ ) {
				const int ti = scene.triIndex[i];
				const giTri &t = scene.tris[ti];
				if ( !scene.surfs[t.surf].occluder && !scene.surfs[t.surf].sky )
					continue;
				// Moller-Trumbore ray / triangle test
				gvec3 p = gcross( d, t.e2 );
				float det = gdot( t.e1, p );
				if ( fabsf( det ) < 1e-9f )
					continue;
				float idet = 1.0f / det;
				gvec3 s = o - t.v0;
				float u = gdot( s, p ) * idet;
				if ( u < 0 || u > 1 )
					continue;
				gvec3 q = gcross( s, t.e1 );
				float v = gdot( d, q ) * idet;
				if ( v < 0 || u + v > 1 )
					continue;
				float tt = gdot( t.e2, q ) * idet;
				// Faces seen from behind count as a little farther away than they are.
				// Maps often have two faces in the same spot facing opposite ways (a floor
				// and the underside of the slab on it, a door frame against a step). The
				// ray hits both at the same distance, and picking the back one at random
				// made whole faces black. This way the face that looks at the ray wins.
				const float score = !anyHit && gdot( d, t.n ) > 0 ? tt + DEVOGI_BACKFACE_BIAS : tt;	// shadow rays take any hit
				if ( tt > tmin && score < bestScore ) {
					bestScore = score;
					hit.t = tt;
					hit.tri = ti;
					hit.u = u;
					hit.v = v;
					if ( anyHit )
						return true;
				}
			}
		}
		else if ( sp < 62 ) {
			stack[sp++] = node.left;
			stack[sp++] = node.left + 1;
		}
	}
	return hit.tri >= 0;
}

/*
===========================================================================
Shader helpers: surface colours and the sky's sun colour
===========================================================================
*/

// the text of a shader, from the host (the game's or the compiler's shader scripts)
static const char *R_DevoGI_FindShaderText( const char *shaderName ) {
	return ( g_host && g_host->shaderText ) ? g_host->shaderText( shaderName ) : NULL;
}

// first real texture of a shader ("map"/"clampmap" stage), or the shader name itself
static void gi_shader_texture( const char *shaderName, char *out, int outSize ) {
	Q_strncpyz( out, shaderName, outSize );
	const char *p = R_DevoGI_FindShaderText( shaderName );
	if ( !p )
		return;
	/*
	The first stage's colour texture. PBR material files (.mtr, which the game reads in
	place of a .shader of the same name) keep their extra maps under their own keywords
	(normalMap, normalHeightMap, specularMap, rmoMap...), or mark a whole stage as one
	("stage normalMap" with a plain "map" in it): those stages hold no colour.
	*/
	int depth = 0;
	char stageMap[MAX_QPATH] = "";
	bool colourStage = true;
	while ( 1 ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( token[0] == '{' ) {
			if ( ++depth == 2 ) {
				stageMap[0] = '\0';
				colourStage = true;
			}
			continue;
		}
		if ( token[0] == '}' ) {
			if ( depth == 2 && stageMap[0] && colourStage ) {
				Q_strncpyz( out, stageMap, outSize );
				return;
			}
			if ( --depth <= 0 )
				break;
			continue;
		}
		if ( depth == 2 && !Q_stricmp( token, "stage" ) ) {
			token = COM_ParseExt( &p, qfalse );
			colourStage = !token[0] || !Q_stricmp( token, "diffuseMap" ) || !Q_stricmp( token, "colorMap" );
			continue;
		}
		if ( depth >= 2 && !stageMap[0] && ( !Q_stricmp( token, "map" ) || !Q_stricmp( token, "clampmap" ) ) ) {
			token = COM_ParseExt( &p, qfalse );
			if ( token[0] && token[0] != '$' && token[0] != '*' )
				Q_strncpyz( stageMap, token, sizeof( stageMap ) );
		}
	}
}

// Average colour of a surface's texture = how it tints the light it reflects.
static gvec3 gi_shader_albedo( const char *shaderName ) {
	char texName[MAX_QPATH];
	gi_shader_texture( shaderName, texName, sizeof( texName ) );
	COM_StripExtension( texName, texName, sizeof( texName ) );

	byte *pic = NULL;
	int w = 0, h = 0;
	dg_load_image( texName, &pic, &w, &h );
	if ( !pic || w <= 0 || h <= 0 ) {
		if ( pic )
			dg_free_image( pic );
		return gvec3( 0.5f, 0.5f, 0.5f );	// unknown texture: a neutral grey
	}

	double r = 0, g = 0, b = 0, a = 0;
	const int step = ( w * h > 65536 ) ? 4 : 1;
	for ( int i = 0; i < w * h; i += step ) {
		const float al = pic[i * 4 + 3] / 255.0f;
		r += pic[i * 4 + 0] * al;
		g += pic[i * 4 + 1] * al;
		b += pic[i * 4 + 2] * al;
		a += al;
	}
	dg_free_image( pic );
	if ( a < 1 )
		return gvec3( 0.5f, 0.5f, 0.5f );

	gvec3 c( (float)( r / a / 255.0 ), (float)( g / a / 255.0 ), (float)( b / a / 255.0 ) );
	// like q3map2's radiosity: nothing reflects more than 90%, so light can't build up forever
	float m = Q_max( c.x, Q_max( c.y, c.z ) );
	if ( m > 0.9f )
		c = c * ( 0.9f / m );
	return c;
}

// the sun colour of a sky shader (from q3map_sun / q3map_sunExt / sun), brightest channel = 1
static bool gi_sky_sun_color( const char *shaderName, gvec3 &tint ) {
	const char *p = R_DevoGI_FindShaderText( shaderName );
	if ( !p )
		return false;
	int depth = 0;
	while ( 1 ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			return false;
		if ( token[0] == '{' ) { depth++; continue; }
		if ( token[0] == '}' ) { if ( --depth <= 0 ) return false; continue; }
		if ( !Q_stricmp( token, "q3map_sun" ) || !Q_stricmp( token, "q3map_sunExt" ) || !Q_stricmp( token, "sun" )
			|| !Q_stricmp( token, "q3gl2_sun" ) ) {
			float c[3];
			for ( int i = 0; i < 3; i++ )
				c[i] = atof( COM_ParseExt( &p, qfalse ) );
			const float m = Q_max( c[0], Q_max( c[1], c[2] ) );
			if ( m <= 1e-4f )
				return false;
			tint = gvec3( c[0] / m, c[1] / m, c[2] / m );
			return true;
		}
	}
}

/*
The sky as a light source. Its light comes from the sky box images themselves
(skyParms <farbox>: six faces _rt _bk _lf _ft _up _dn), looked up by direction,
so a bright horizon, a sunset side or a dark storm half light the level the way
they look. Each face is boiled down to 16x16 average colours. Without images the
sky shines in one colour (its first texture's average, or the sun's colour).
*/
struct giSky {
	bool	images = false;
	gvec3	face[6][16][16];
	gvec3	uniform = gvec3( 0.5f, 0.5f, 0.5f );
	float	scale = 0.0f;		// image colour (0..1) -> light, in lightmap units
};
static giSky gi_sky;

// loads one sky box face into 16x16 averages; false if the image is missing
static bool gi_sky_face( const char *name, gvec3 out[16][16] ) {
	byte *pic = NULL;
	int w = 0, h = 0;
	dg_load_image( name, &pic, &w, &h );
	if ( !pic || w <= 0 || h <= 0 ) {
		if ( pic )
			dg_free_image( pic );
		return false;
	}
	for ( int by = 0; by < 16; by++ ) {
		for ( int bx = 0; bx < 16; bx++ ) {
			double r = 0, g = 0, b = 0;
			int n = 0;
			const int x0 = bx * w / 16, x1 = Q_max( x0 + 1, ( bx + 1 ) * w / 16 );
			const int y0 = by * h / 16, y1 = Q_max( y0 + 1, ( by + 1 ) * h / 16 );
			const int step = Q_max( 1, ( x1 - x0 ) / 8 );
			for ( int y = y0; y < y1; y += step )
				for ( int x = x0; x < x1; x += step, n++ ) {
					const byte *px = &pic[( (size_t)y * w + x ) * 4];
					r += px[0]; g += px[1]; b += px[2];
				}
			out[by][bx] = n ? gvec3( (float)( r / n / 255.0 ), (float)( g / n / 255.0 ), (float)( b / n / 255.0 ) ) : gvec3();
		}
	}
	dg_free_image( pic );
	return true;
}

// reads a sky shader: its sky box images (skyParms) or, failing that, its first texture
static void gi_sky_setup( const char *shaderName, const gvec3 &tint ) {
	gi_sky.images = false;
	gi_sky.uniform = tint;
	const char *p = R_DevoGI_FindShaderText( shaderName );
	char farbox[MAX_QPATH] = "";
	int depth = 0;
	while ( p ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( token[0] == '{' ) { depth++; continue; }
		if ( token[0] == '}' ) { if ( --depth <= 0 ) break; continue; }
		if ( depth == 1 && !Q_stricmp( token, "skyparms" ) ) {
			token = COM_ParseExt( &p, qfalse );
			if ( token[0] && token[0] != '-' )
				Q_strncpyz( farbox, token, sizeof( farbox ) );
		}
	}
	if ( farbox[0] ) {
		// the face order and orientation of Q3's sky box (tr_sky.c)
		static const char *suffix[6] = { "rt", "bk", "lf", "ft", "up", "dn" };
		bool all = true;
		for ( int f = 0; f < 6 && all; f++ ) {
			char name[MAX_QPATH];
			Com_sprintf( name, sizeof( name ), "%s_%s", farbox, suffix[f] );
			all = gi_sky_face( name, gi_sky.face[f] );
		}
		gi_sky.images = all;
	}
	if ( !gi_sky.images ) {
		char tex[MAX_QPATH];
		gi_shader_texture( shaderName, tex, sizeof( tex ) );
		if ( Q_stricmp( tex, shaderName ) ) {
			gvec3 c = gi_shader_albedo( tex );
			if ( c.x + c.y + c.z > 0.05f )
				gi_sky.uniform = c;
		}
	}

	/*
	The colour of the sky light. A sky picture is blue where the light is not: the blue
	of the sky is only part of the light outdoors, and lighting everything with it made
	the whole level blue. So the sky keeps its brightness, direction by direction (a
	bright horizon, clouds), but all of it takes one colour: the sun's, when the sky has a
	sun, or else the sky's own average colour.
	*/
	gvec3 colour;
	if ( gi_hasSun ) {
		colour = gi_sunColor;
	} else if ( gi_sky.images ) {
		for ( int f = 0; f < 6; f++ )
			for ( int y = 0; y < 16; y++ )
				for ( int x = 0; x < 16; x++ )
					colour += gi_sky.face[f][y][x];
	} else {
		colour = gi_sky.uniform;
	}
	const float cl = gi_luma( colour );
	if ( cl > 1e-4f ) {
		colour = colour * ( 1.0f / cl );	// brightness 1: the sky picture brings the brightness
		if ( gi_sky.images ) {
			for ( int f = 0; f < 6; f++ )
				for ( int y = 0; y < 16; y++ )
					for ( int x = 0; x < 16; x++ )
						gi_sky.face[f][y][x] = colour * gi_luma( gi_sky.face[f][y][x] );
		}
		gi_sky.uniform = colour * gi_luma( gi_sky.uniform );
	}
}

// the light the sky sends from direction d (pointing away from the scene, into the sky)
static gvec3 gi_sky_radiance( const gvec3 &d ) {
	if ( !gi_sky.images )
		return gi_sky.uniform * gi_sky.scale;
	// which face, and where on it (the inverse of tr_sky.c's MakeSkyVec)
	const float ax = fabsf( d.x ), ay = fabsf( d.y ), az = fabsf( d.z );
	int f;
	float s, t;
	if ( ax >= ay && ax >= az ) {
		if ( d.x > 0 ) { f = 0; s = -d.y / ax; t = d.z / ax; }
		else { f = 1; s = d.y / ax; t = d.z / ax; }
	} else if ( ay >= az ) {
		if ( d.y > 0 ) { f = 2; s = d.x / ay; t = d.z / ay; }
		else { f = 3; s = -d.x / ay; t = d.z / ay; }
	} else {
		if ( d.z > 0 ) { f = 4; s = -d.y / az; t = -d.x / az; }
		else { f = 5; s = -d.y / az; t = d.x / az; }
	}
	const int x = Com_Clampi( 0, 15, (int)( ( s + 1.0f ) * 0.5f * 16.0f ) );
	const int y = Com_Clampi( 0, 15, (int)( ( 1.0f - ( t + 1.0f ) * 0.5f ) * 16.0f ) );
	return gi_sky.face[f][y][x] * gi_sky.scale;
}

// the light a glowing (unlit) surface sends out at texture coordinates (s, t)
static inline gvec3 gi_emit_radiance( const giShader &sh, float s, float t ) {
	const float fs = s - floorf( s ), ft = t - floorf( t );
	const int x = Com_Clampi( 0, sh.emitW - 1, (int)( fs * sh.emitW ) );
	const int y = Com_Clampi( 0, sh.emitH - 1, (int)( ft * sh.emitH ) );
	return sh.emit[(size_t)y * sh.emitW + x];
}

/*
===========================================================================
Light entities kept in the BSP

Usually q3map2 removes "light" entities from the compiled map, but maps
compiled with -keeplights (or by DevoQ3Map2) still have them.
===========================================================================
*/

struct giPointLight {
	gvec3	origin;
	gvec3	color;		// colour already multiplied by strength
	float	radius;
	bool	linear;
};

static void gi_parse_lights( const char *ents, int len, std::vector<giPointLight> &lights ) {
	if ( !ents || len <= 0 )
		return;
	std::vector<char> text( ents, ents + len );
	text.push_back( 0 );
	const char *p = text.data();

	while ( 1 ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( token[0] != '{' )
			continue;

		char classname[MAX_QPATH] = "";
		float origin[3] = { 0, 0, 0 }, color[3] = { 1, 1, 1 };
		float intensity = 300;
		int style = 0, spawnflags = 0;
		bool hasTarget = false;

		while ( 1 ) {
			char key[MAX_KEY];
			token = COM_ParseExt( &p, qtrue );
			if ( !token[0] || token[0] == '}' )
				break;
			Q_strncpyz( key, token, sizeof( key ) );
			token = COM_ParseExt( &p, qtrue );
			if ( !token[0] )
				break;
			if ( !Q_stricmp( key, "classname" ) )
				Q_strncpyz( classname, token, sizeof( classname ) );
			else if ( !Q_stricmp( key, "origin" ) )
				sscanf( token, "%f %f %f", &origin[0], &origin[1], &origin[2] );
			else if ( !Q_stricmp( key, "light" ) || !Q_stricmp( key, "_light" ) )
				intensity = atof( token );
			else if ( !Q_stricmp( key, "_color" ) || !Q_stricmp( key, "color" ) )
				sscanf( token, "%f %f %f", &color[0], &color[1], &color[2] );
			else if ( !Q_stricmp( key, "style" ) )
				style = atoi( token );
			else if ( !Q_stricmp( key, "spawnflags" ) )
				spawnflags = atoi( token );
			else if ( !Q_stricmp( key, "targetname" ) )
				hasTarget = true;
		}

		if ( Q_stricmp( classname, "light" ) )
			continue;
		// switchable / flickering lights live in their own light style and are left alone
		if ( style != 0 || hasTarget || intensity <= 0 )
			continue;

		float m = Q_max( color[0], Q_max( color[1], color[2] ) );
		if ( m > 1.0f ) { color[0] /= m; color[1] /= m; color[2] /= m; }

		giPointLight l;
		l.origin = gvec3( origin );
		l.linear = ( spawnflags & 1 ) != 0;
		// q3map2's point light: strength * 7500, fading with the square of the distance
		const float photons = intensity * ( l.linear ? 1.0f : 7500.0f );
		l.color = gvec3( color ) * photons;
		l.radius = l.linear ? intensity * 8.0f : sqrtf( photons );
		lights.push_back( l );
	}
}

/*
===========================================================================
Lightmap texels

A lightmap page is a grid of texels. For every texel that a surface covers
we work out where it is in the world (pos), which way it faces (normal) and
how big it is in game units (size). Everything below works on these.
===========================================================================
*/

struct giTexel {
	gvec3	pos;		// sample point in the world
	gvec3	normal;		// smooth shading normal
	gvec3	faceNormal;	// normal of the flat triangle underneath (used for ray offsets)
	float	size;		// edge length of this texel in game units
	float	sizeMax;	// its longer side: a stretched texel (a steep slope whose lightmap
						// was projected from above) is much longer one way than the other
	bool	edge;		// its centre lies just outside its triangle (a border texel)
	bool	buried;		// its centre was inside solid geometry (a floor running on under a wall):
						// nobody sees it, it takes the light of its nearest visible neighbour
	int		page;
	int		x, y;
	int		style;		// light style slot of the owning surface (0..3)
	int		styleValue;	// the light style in that slot (0 = always on)
	int		surf;
};

struct giBake {
	giScene						scene;
	std::vector<giTexel>		texels;
	std::vector<int>			owner;		// per page pixel: which texel lives there (-1 = none)
	std::vector<int>			bspSurf;	// per original 128x128 page pixel: owning surface, or -1
											// (also -1 for border texels buried in a wall)
	std::vector<float>			direct;		// direct light, per page pixel rgb
	std::vector<float>			light;		// direct + bounce light so far, per page pixel rgb
	std::vector<float>			indirect;	// bounce light per texel: rgb + ambient occlusion
	std::vector<float>			sunVis;		// how much of the sun each texel sees, 0..1 (for live light)
	std::vector<float>			contact;	// live bake: each texel's contact shadow, 1 = open (gi_contact_ao)
	std::vector<gvec3>			liveDirect;	// live bake: each texel's direct light from the lamps (no sun),
											// baked into the live layer (see dgLiveLighting::lampsBaked)
	int							numPages;
	gvec3						skyColor;
	float						texelSize;	// typical texel size (median), for filter radii
};

/*
Normal maps. The baked light follows the bumps of a surface's normal map the way the
renderer's live light does: each lightmap texel's shading normal is tilted by the
normal map, averaged over the patch of texture the texel covers (a texel is about a
unit across at the default detail, so fine grain averages out and larger shapes -
bricks, panels, grooves - show in the light). The map is found like the renderer
finds it: the shader's (or .mtr's) "normalMap" / "normalHeightMap", a stage marked
"stage normalMap", or else the colour texture's name plus _n or _nh. Decoded like
the renderer: x and y from red and green around the middle, z made up to unit length,
x along the texture's s direction and y along its t direction.
*/
struct giNormalMap {
	int						w = 0, h = 0;
	std::vector<int8_t>		xy;		// per pixel: x, y in -127..127
};
static std::vector<giNormalMap>	gi_normalMaps;		// per BSP shader (empty: none)

static bool gi_shader_normal_map( const char *shaderName, char *out, int outSize ) {
	out[0] = '\0';
	const char *p = R_DevoGI_FindShaderText( shaderName );
	if ( p ) {
		int depth = 0;
		bool normalStage = false;
		char stageMap[MAX_QPATH] = "";
		while ( 1 ) {
			const char *token = COM_ParseExt( &p, qtrue );
			if ( !token[0] )
				break;
			if ( token[0] == '{' ) {
				if ( ++depth == 2 ) {
					normalStage = false;
					stageMap[0] = '\0';
				}
				continue;
			}
			if ( token[0] == '}' ) {
				if ( depth == 2 && normalStage && stageMap[0] ) {
					Q_strncpyz( out, stageMap, outSize );
					break;
				}
				if ( --depth <= 0 )
					break;
				continue;
			}
			if ( depth < 2 )
				continue;
			if ( !Q_stricmp( token, "normalMap" ) || !Q_stricmp( token, "normalHeightMap" ) || !Q_stricmp( token, "normalParallaxMap" ) ) {
				token = COM_ParseExt( &p, qfalse );
				if ( token[0] && token[0] != '$' )
					Q_strncpyz( out, token, outSize );
				break;
			}
			if ( !Q_stricmp( token, "stage" ) ) {
				token = COM_ParseExt( &p, qfalse );
				normalStage = !Q_stricmp( token, "normalMap" ) || !Q_stricmp( token, "normalParallaxMap" );
				continue;
			}
			if ( !stageMap[0] && ( !Q_stricmp( token, "map" ) || !Q_stricmp( token, "clampmap" ) ) ) {
				token = COM_ParseExt( &p, qfalse );
				if ( token[0] && token[0] != '$' && token[0] != '*' )
					Q_strncpyz( stageMap, token, sizeof( stageMap ) );
			}
		}
	}
	COM_StripExtension( out, out, outSize );
	return out[0] != '\0';
}

static void gi_load_normal_maps( const giScene &scene, const byte *fileBase ) {
	gi_normalMaps.clear();
	if ( g_set.normalMaps <= 0.0f || !fileBase )
		return;
	const dheader_t *header = (const dheader_t *)fileBase;
	const lump_t &l = header->lumps[LUMP_SHADERS];
	const dshader_t *in = (const dshader_t *)( fileBase + l.fileofs );
	const int count = l.filelen / (int)sizeof( dshader_t );
	gi_normalMaps.resize( Q_max( 0, count ) );
	int found = 0;
	for ( int i = 0; i < count; i++ ) {
		if ( i < (int)scene.shaders.size() && ( scene.shaders[i].surfaceFlags & ( SURF_SKY | SURF_NODRAW ) ) )
			continue;
		// the explicit one, or the colour texture's _n / _nh twin
		char names[3][MAX_QPATH];
		int numNames = 0;
		if ( gi_shader_normal_map( in[i].shader, names[0], MAX_QPATH ) )
			numNames = 1;
		else {
			char tex[MAX_QPATH];
			gi_shader_texture( in[i].shader, tex, sizeof( tex ) );
			COM_StripExtension( tex, tex, sizeof( tex ) );
			Com_sprintf( names[0], MAX_QPATH, "%s_n", tex );
			Com_sprintf( names[1], MAX_QPATH, "%s_nh", tex );
			numNames = 2;
		}
		for ( int n = 0; n < numNames; n++ ) {
			byte *pic = NULL;
			int w = 0, h = 0;
			dg_load_image( names[n], &pic, &w, &h );
			if ( !pic || w <= 0 || h <= 0 ) {
				if ( pic )
					dg_free_image( pic );
				continue;
			}
			giNormalMap &nm = gi_normalMaps[i];
			nm.w = w;
			nm.h = h;
			nm.xy.resize( (size_t)w * h * 2 );
			for ( size_t k = 0; k < (size_t)w * h; k++ ) {
				nm.xy[k * 2 + 0] = (int8_t)Com_Clampi( -127, 127, (int)pic[k * 4 + 0] - 128 );
				nm.xy[k * 2 + 1] = (int8_t)Com_Clampi( -127, 127, (int)pic[k * 4 + 1] - 128 );
			}
			dg_free_image( pic );
			found++;
			break;
		}
	}
	dg_print( "DevoGI: %d surfaces have normal maps, their bumps go into the baked light\n", found );
}

// the normal map's direction at texture coordinates (s, t), in its own space (z out of the surface)
static inline gvec3 gi_normal_map_sample( const giNormalMap &nm, float s, float t ) {
	float fx = ( s - floorf( s ) ) * nm.w, fy = ( t - floorf( t ) ) * nm.h;
	const int x = Com_Clampi( 0, nm.w - 1, (int)fx ), y = Com_Clampi( 0, nm.h - 1, (int)fy );
	const int8_t *p = &nm.xy[( (size_t)y * nm.w + x ) * 2];
	const float nx = p[0] / 254.0f * g_set.normalMaps, ny = p[1] / 254.0f * g_set.normalMaps;	// -0.5..0.5, like the renderer
	const float nz = sqrtf( Q_max( 0.0f, 0.25f - nx * nx - ny * ny ) );
	return gvec3( nx, ny, nz );
}

// Draws one triangle into its lightmap page, creating a texel for each pixel it covers.
static void gi_rasterize_tri( giBake &bake, const giTri &t, int style, int page ) {
	const giScene &scene = bake.scene;
	const giVert *v[3] = { &scene.verts[t.vert[0]], &scene.verts[t.vert[1]], &scene.verts[t.vert[2]] };
	float px[3], py[3];
	for ( int i = 0; i < 3; i++ ) {
		px[i] = v[i]->lm[style][0] * DEVOGI_LM_SIZE;
		py[i] = v[i]->lm[style][1] * DEVOGI_LM_SIZE;
	}
	const float area = ( px[1] - px[0] ) * ( py[2] - py[0] ) - ( px[2] - px[0] ) * ( py[1] - py[0] );
	if ( fabsf( area ) < 1e-6f )
		return;

	// texel size = sqrt( world area / lightmap area ) of this triangle
	const gvec3 cr = gcross( t.e1, t.e2 );
	const float worldArea = 0.5f * sqrtf( gdot( cr, cr ) );
	const float texelSize = sqrtf( worldArea / ( 0.5f * fabsf( area ) ) );
	// how far one pixel to the right / one pixel down goes in the world
	const gvec3 perX = ( t.e1 * ( py[2] - py[0] ) - t.e2 * ( py[1] - py[0] ) ) * ( 1.0f / area );
	const gvec3 perY = ( t.e2 * ( px[1] - px[0] ) - t.e1 * ( px[2] - px[0] ) ) * ( 1.0f / area );
	const float texelSizeMax = Q_max( texelSize, Q_max( sqrtf( gdot( perX, perX ) ), sqrtf( gdot( perY, perY ) ) ) );

	int x0 = Q_max( 0, (int)floorf( Q_min( px[0], Q_min( px[1], px[2] ) ) - 1 ) );
	int y0 = Q_max( 0, (int)floorf( Q_min( py[0], Q_min( py[1], py[2] ) ) - 1 ) );
	int x1 = Q_min( DEVOGI_LM_SIZE - 1, (int)ceilf( Q_max( px[0], Q_max( px[1], px[2] ) ) + 1 ) );
	int y1 = Q_min( DEVOGI_LM_SIZE - 1, (int)ceilf( Q_max( py[0], Q_max( py[1], py[2] ) ) + 1 ) );

	// a little slack so the border texels (half outside the triangle) get covered too
	const float slack = 0.75f / sqrtf( fabsf( area ) );

	// the surface's normal map (see gi_load_normal_maps): the texture's s and t directions
	// in the world, and how far the texture coordinates move per lightmap pixel
	const int shaderIndex = scene.surfs[t.surf].shader;
	const giNormalMap *nmap = ( shaderIndex >= 0 && shaderIndex < (int)gi_normalMaps.size()
		&& gi_normalMaps[shaderIndex].w > 0 ) ? &gi_normalMaps[shaderIndex] : NULL;
	gvec3 dPds, dPdt;
	float stPerX[2] = { 0, 0 }, stPerY[2] = { 0, 0 };
	int nmSamples = 1;
	if ( nmap ) {
		const float ds1 = v[1]->st[0] - v[0]->st[0], dt1 = v[1]->st[1] - v[0]->st[1];
		const float ds2 = v[2]->st[0] - v[0]->st[0], dt2 = v[2]->st[1] - v[0]->st[1];
		const float det = ds1 * dt2 - ds2 * dt1;
		if ( fabsf( det ) < 1e-10f ) {
			nmap = NULL;	// no texture mapping to follow
		} else {
			dPds = ( t.e1 * dt2 - t.e2 * dt1 ) * ( 1.0f / det );
			dPdt = ( t.e2 * ds1 - t.e1 * ds2 ) * ( 1.0f / det );
			for ( int k = 0; k < 2; k++ ) {
				const float a = v[1]->st[k] - v[0]->st[k], b = v[2]->st[k] - v[0]->st[k];
				stPerX[k] = ( a * ( py[2] - py[0] ) - b * ( py[1] - py[0] ) ) / area;
				stPerY[k] = ( b * ( px[1] - px[0] ) - a * ( px[2] - px[0] ) ) / area;
			}
			// enough samples across the texel's patch of texture, up to 4 x 4
			const float span = Q_max( fabsf( stPerX[0] ) + fabsf( stPerY[0] ), 0.0f ) * nmap->w
				+ Q_max( fabsf( stPerX[1] ) + fabsf( stPerY[1] ), 0.0f ) * nmap->h;
			nmSamples = Com_Clampi( 1, 4, (int)ceilf( span * 0.5f ) );
		}
	}

	for ( int y = y0; y <= y1; y++ ) {
		for ( int x = x0; x <= x1; x++ ) {
			const float cx = x + 0.5f, cy = y + 0.5f;
			float w1 = ( ( cx - px[0] ) * ( py[2] - py[0] ) - ( px[2] - px[0] ) * ( cy - py[0] ) ) / area;
			float w2 = ( ( px[1] - px[0] ) * ( cy - py[0] ) - ( cx - px[0] ) * ( py[1] - py[0] ) ) / area;
			float w0 = 1 - w1 - w2;
			if ( w0 < -slack || w1 < -slack || w2 < -slack )
				continue;
			const int pix = ( page * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x;
			const bool inside = w0 >= 0 && w1 >= 0 && w2 >= 0;
			if ( bake.owner[pix] >= 0 && !inside )
				continue;	// already taken; only a texel truly inside its triangle may replace it
			w0 = Q_max( 0.0f, w0 ); w1 = Q_max( 0.0f, w1 ); w2 = Q_max( 0.0f, w2 );
			const float ws = w0 + w1 + w2;
			w0 /= ws; w1 /= ws; w2 /= ws;

			giTexel tx;
			tx.pos = v[0]->xyz * w0 + v[1]->xyz * w1 + v[2]->xyz * w2;
			if ( !inside ) {
				// A border texel gets clamped onto the triangle's edge. Where a floor meets a
				// wall, that edge sits exactly in the wall's plane, and a ray starting on a
				// wall can't see it - so the texel would catch sun through the wall and leave
				// a bright line along its foot. Nudging it a quarter unit inwards fixes that.
				const gvec3 centre = ( v[0]->xyz + v[1]->xyz + v[2]->xyz ) * ( 1.0f / 3.0f );
				const gvec3 in = centre - tx.pos;
				const float len = sqrtf( gdot( in, in ) );
				if ( len > 1e-3f )
					tx.pos += in * ( Q_min( 0.25f, len * 0.5f ) / len );
			}
			tx.normal = gnorm( v[0]->normal * w0 + v[1]->normal * w1 + v[2]->normal * w2 );
			if ( gdot( tx.normal, t.n ) < 0.2f )
				tx.normal = t.n;	// broken smoothing normals: use the flat face normal
			if ( nmap ) {
				// the normal map, averaged over the patch of texture this texel covers
				const float s0 = v[0]->st[0] * w0 + v[1]->st[0] * w1 + v[2]->st[0] * w2;
				const float t0 = v[0]->st[1] * w0 + v[1]->st[1] * w1 + v[2]->st[1] * w2;
				gvec3 sum;
				for ( int sy = 0; sy < nmSamples; sy++ ) {
					for ( int sx = 0; sx < nmSamples; sx++ ) {
						const float ox = ( sx + 0.5f ) / nmSamples - 0.5f, oy = ( sy + 0.5f ) / nmSamples - 0.5f;
						sum += gi_normal_map_sample( *nmap, s0 + stPerX[0] * ox + stPerY[0] * oy, t0 + stPerX[1] * ox + stPerY[1] * oy );
					}
				}
				// the texture's directions around this texel's normal (the renderer's tangent frame)
				const gvec3 N = tx.normal;
				gvec3 T = dPds - N * gdot( dPds, N );
				if ( gdot( T, T ) > 1e-12f ) {
					T = gnorm( T );
					gvec3 B = gcross( N, T );
					if ( gdot( B, dPdt ) < 0 )
						B = B * -1.0f;
					const gvec3 bent = gnorm( T * sum.x + B * sum.y + N * sum.z );
					if ( gdot( bent, t.n ) > 0.2f )
						tx.normal = bent;
				}
			}
			tx.faceNormal = t.n;
			tx.size = texelSize;
			tx.sizeMax = texelSizeMax;
			tx.edge = !inside;
			tx.buried = false;
			tx.page = page;
			tx.x = x;
			tx.y = y;
			tx.style = style;
			tx.styleValue = scene.surfs[t.surf].lightmapStyle[style];
			tx.surf = t.surf;

			if ( bake.owner[pix] >= 0 ) {
				bake.texels[bake.owner[pix]] = tx;
			} else {
				bake.owner[pix] = (int)bake.texels.size();
				bake.texels.push_back( tx );
			}
		}
	}
}

static void gi_build_texels( giBake &bake ) {
	const giScene &scene = bake.scene;
	bake.owner.assign( bake.numPages * DEVOGI_LM_SIZE * DEVOGI_LM_SIZE, -1 );
	for ( const giTri &t : scene.tris ) {
		const giSurf &s = scene.surfs[t.surf];
		if ( s.sky )
			continue;
		for ( int k = 0; k < MAXLIGHTMAPS; k++ ) {
			if ( s.lightmapStyle[k] == LS_LSNONE )
				continue;
			const int page = s.lightmapNum[k];
			if ( page < 0 || page >= bake.numPages )
				continue;
			gi_rasterize_tri( bake, t, k, page );
		}
	}
}

/*
===========================================================================
Surfaces that share a spot in the lightmap

When the original compiler (q3map2) saw two surfaces whose light came out
exactly the same - two identical stair steps, the two ends of a bench - it
stored that light once and pointed both surfaces at it. Fine for the old
lighting, but DevoGI lights every surface on its own: one spot can only hold
one surface's light, so the other surface showed light from somewhere else
(often black). Here every sharing surface after the first gets its own spot,
on new pages added after the BSP's own. The renderer moves the surfaces the
same way when it loads the map (DG_ApplyLightmapMoves).
===========================================================================
*/

#define DEVOGI_MOVE_PAD	2	// empty pixels kept around each moved surface (at 128 per page)

// calls fn( x, y, inside ) for every pixel of a 128x128 page that a triangle covers
// (the same coverage gi_rasterize_tri uses, including its slack for border pixels);
// inside: the pixel's centre lies clearly inside the triangle, not just near its edge
template<typename F>
static void gi_cover_tri_128( const giScene &scene, const giTri &t, F fn ) {
	const int N = DEVOGI_BSP_LM_SIZE;
	float px[3], py[3];
	for ( int i = 0; i < 3; i++ ) {
		px[i] = scene.verts[t.vert[i]].lm[0][0] * N;
		py[i] = scene.verts[t.vert[i]].lm[0][1] * N;
	}
	const float area = ( px[1] - px[0] ) * ( py[2] - py[0] ) - ( px[2] - px[0] ) * ( py[1] - py[0] );
	if ( fabsf( area ) < 1e-6f )
		return;
	const float slack = 0.75f / sqrtf( fabsf( area ) );
	const float margin = 0.05f / sqrtf( fabsf( area ) );	// a twentieth of a pixel inside
	const int x0 = Q_max( 0, (int)floorf( Q_min( px[0], Q_min( px[1], px[2] ) ) - 1 ) );
	const int y0 = Q_max( 0, (int)floorf( Q_min( py[0], Q_min( py[1], py[2] ) ) - 1 ) );
	const int x1 = Q_min( N - 1, (int)ceilf( Q_max( px[0], Q_max( px[1], px[2] ) ) + 1 ) );
	const int y1 = Q_min( N - 1, (int)ceilf( Q_max( py[0], Q_max( py[1], py[2] ) ) + 1 ) );
	for ( int y = y0; y <= y1; y++ ) {
		for ( int x = x0; x <= x1; x++ ) {
			const float cx = x + 0.5f, cy = y + 0.5f;
			const float w1 = ( ( cx - px[0] ) * ( py[2] - py[0] ) - ( px[2] - px[0] ) * ( cy - py[0] ) ) / area;
			const float w2 = ( ( px[1] - px[0] ) * ( cy - py[0] ) - ( cx - px[0] ) * ( py[1] - py[0] ) ) / area;
			const float w0 = 1 - w1 - w2;
			if ( w0 >= -slack && w1 >= -slack && w2 >= -slack )
				fn( x, y, w0 > margin && w1 > margin && w2 > margin );
		}
	}
}

/*
Finds the sharing surfaces and moves them (in the bake's own copy of the
geometry), along with every surface that gets more detail (detail[surf] > 1:
that many times more lightmap pixels each way, see gi_detail_scales). Returns the new number of lightmap pages; "moves" says what moved.
"srcOut" gets the BSP's own 128x128 lightmaps with every moved surface's old
light copied to its new spot: the old light is still used for light styles and
for matching the lamps' brightness.
*/
static int gi_unshare_lightmaps( giScene &scene, const byte *src, int bspPages, const std::vector<int> &detail,
	std::vector<dgLightmapMove> &moves, std::vector<byte> &srcOut ) {
	const int N = DEVOGI_BSP_LM_SIZE;
	moves.clear();
	srcOut.assign( src, src + (size_t)bspPages * N * N * 3 );
	const int numSurfs = (int)scene.surfs.size();

	// maps with deluxemaps (light directions on every odd page) are left alone:
	// their page numbering has to stay as it is
	bool anyOdd = false;
	for ( const giSurf &gs : scene.surfs )
		if ( gs.lightmapNum[0] >= 0 && ( gs.lightmapNum[0] & 1 ) )
			anyOdd = true;
	if ( bspPages > 1 && !anyOdd )
		return bspPages;

	// each surface's triangles (they were added surface by surface)
	std::vector<int> firstTri( numSurfs + 1, 0 );
	for ( const giTri &t : scene.tris )
		firstTri[t.surf + 1]++;
	for ( int i = 0; i < numSurfs; i++ )
		firstTri[i + 1] += firstTri[i];

	// walk the surfaces, biggest first: the first one to cover a pixel owns it. A surface is
	// a sharer if most of its pixels are already owned by another one, or if any pixel
	// well inside it is also well inside another surface (the old compiler fits small
	// surfaces into unused corners of big odd-shaped ones; two surfaces truly sharing
	// a pixel, not just touching at a border, only happens when the light is shared).
	std::vector<int> owner( (size_t)bspPages * N * N, -1 );
	std::vector<int> ownerInside( (size_t)bspPages * N * N, -1 );	// the same, clearly inside only
	std::vector<int> toMove;
	std::vector<int> mine, mineInside;

	// biggest surfaces first: of two that share, the bigger one keeps its spot and the
	// smaller one moves (a thin face drawn inside a big one's block can't claim it)
	std::vector<std::pair<float, int>> bySize( numSurfs );
	for ( int s = 0; s < numSurfs; s++ ) {
		float lmArea = 0;
		for ( int ti = firstTri[s]; ti < firstTri[s + 1]; ti++ ) {
			const giTri &t = scene.tris[ti];
			const float *a = scene.verts[t.vert[0]].lm[0], *b = scene.verts[t.vert[1]].lm[0], *c = scene.verts[t.vert[2]].lm[0];
			lmArea += 0.5f * fabsf( ( b[0] - a[0] ) * ( c[1] - a[1] ) - ( c[0] - a[0] ) * ( b[1] - a[1] ) );
		}
		bySize[s] = std::make_pair( -lmArea, s );
	}
	std::sort( bySize.begin(), bySize.end() );

	for ( const std::pair<float, int> &entry : bySize ) {
		const int s = entry.second;
		const giSurf &gs = scene.surfs[s];
		const int page = gs.lightmapNum[0];
		if ( page < 0 || page >= bspPages || gs.lightmapStyle[0] == LS_LSNONE || gs.sky )
			continue;
		bool extraStyles = false;	// switchable lights: more slots that would have to move too
		for ( int k = 1; k < MAXLIGHTMAPS; k++ )
			if ( gs.lightmapStyle[k] != LS_LSNONE )
				extraStyles = true;
		mine.clear();
		mineInside.clear();
		int taken = 0, takenInside = 0;
		for ( int ti = firstTri[s]; ti < firstTri[s + 1]; ti++ ) {
			gi_cover_tri_128( scene, scene.tris[ti], [&]( int x, int y, bool inside ) {
				const size_t pix = ( (size_t)page * N + y ) * N + x;
				if ( inside && ownerInside[pix] != s ) {
					if ( ownerInside[pix] >= 0 ) {
						takenInside++;
					} else {
						ownerInside[pix] = s;
						mineInside.push_back( (int)pix );
					}
				}
				if ( owner[pix] == s )
					return;
				if ( owner[pix] >= 0 ) {
					taken++;
				} else {
					owner[pix] = s;
					mine.push_back( (int)pix );
				}
			} );
		}
		const int covered = taken + (int)mine.size();
		if ( !extraStyles && covered > 0 && ( taken * 2 >= covered || takenInside >= 2 ) ) {
			for ( int pix : mine )
				owner[pix] = -1;	// give back what it grabbed: it gets a spot of its own
			for ( int pix : mineInside )
				ownerInside[pix] = -1;
			toMove.push_back( s );
		} else if ( !extraStyles && covered > 0 && s < (int)detail.size() && detail[s] > 1 ) {
			toMove.push_back( s );	// moves for more detail (it keeps its claim, so sharers still move)
		}
	}
	/*
	Surfaces packed right against another one (an owned pixel of another surface next to
	theirs, no empty pixel between) move too. A polygon's edge lies half a pixel past its
	last row of texels, so the GPU's filtering there reads half of the pixel beyond: with
	no gap that is the other surface's light, and with a gap shared by two neighbours
	the padding can hold only one of them - thin bright lines along wall feet and trims.
	A moved surface gets DEVOGI_MOVE_PAD empty pixels all round, so its
	padding is its own. Biggest first again: of two that touch, the smaller one moves.
	*/
	std::vector<char> packedTight( numSurfs, 0 );
	{
		std::vector<char> moving( numSurfs, 0 );
		for ( int m : toMove )
			moving[m] = 1;
		std::vector<char> stays( numSurfs, 0 );
		int crowded = 0;
		for ( const std::pair<float, int> &entry : bySize ) {
			const int s = entry.second;
			const giSurf &gs = scene.surfs[s];
			const int page = gs.lightmapNum[0];
			if ( moving[s] || page < 0 || page >= bspPages || gs.lightmapStyle[0] == LS_LSNONE || gs.sky || getenv( "DEVOGI_NO_PADSPOTS" ) )
				continue;
			bool extraStyles = false;
			for ( int k = 1; k < MAXLIGHTMAPS; k++ )
				if ( gs.lightmapStyle[k] != LS_LSNONE )
					extraStyles = true;
			bool touches = false;
			for ( int ti = firstTri[s]; ti < firstTri[s + 1] && !touches; ti++ ) {
				gi_cover_tri_128( scene, scene.tris[ti], [&]( int x, int y, bool ) {
					if ( touches || owner[( (size_t)page * N + y ) * N + x] != s )
						return;
					for ( int dy = -1; dy <= 1 && !touches; dy++ )
						for ( int dx = -1; dx <= 1; dx++ ) {
							const int xx = x + dx, yy = y + dy;
							if ( xx < 0 || yy < 0 || xx >= N || yy >= N )
								continue;
							const int o = owner[( (size_t)page * N + yy ) * N + xx];
							if ( o >= 0 && o != s && stays[o] ) {
								touches = true;
								break;
							}
						}
				} );
			}
			if ( touches && !extraStyles ) {
				toMove.push_back( s );
				moving[s] = 1;
				packedTight[s] = 1;
				crowded++;
			} else {
				stays[s] = 1;
			}
		}
		dg_print( "DevoGI: %d surfaces packed against another one get their own padded spot\n", crowded );
	}
	if ( toMove.empty() )
		return bspPages;

	// the lightmap rectangle of each surface to move: x0, y0, w0, h0 its block on the old
	// page, scale how much bigger it gets, w, h its new size with an empty border
	struct moveRect_t { int surf, x0, y0, w0, h0, scale, w, h; };
	std::vector<moveRect_t> rects;
	for ( int s : toMove ) {
		float mins[2] = { 1e9f, 1e9f }, maxs[2] = { -1e9f, -1e9f };
		for ( int ti = firstTri[s]; ti < firstTri[s + 1]; ti++ ) {
			for ( int k = 0; k < 3; k++ ) {
				const giVert &v = scene.verts[scene.tris[ti].vert[k]];
				for ( int c = 0; c < 2; c++ ) {
					mins[c] = Q_min( mins[c], v.lm[0][c] * N );
					maxs[c] = Q_max( maxs[c], v.lm[0][c] * N );
				}
			}
		}
		moveRect_t r;
		r.surf = s;
		r.x0 = (int)floorf( mins[0] );
		r.y0 = (int)floorf( mins[1] );
		r.w0 = Q_max( 1, (int)ceilf( maxs[0] ) - r.x0 );
		r.h0 = Q_max( 1, (int)ceilf( maxs[1] ) - r.y0 );
		r.scale = s < (int)detail.size() ? Q_max( 1, detail[s] ) : 1;
		while ( r.scale > 1 && Q_max( r.w0, r.h0 ) * r.scale + 2 * DEVOGI_MOVE_PAD > N )
			r.scale /= 2;	// too big for a page at that detail
		r.w = r.w0 * r.scale + 2 * DEVOGI_MOVE_PAD;
		r.h = r.h0 * r.scale + 2 * DEVOGI_MOVE_PAD;
		if ( r.w > N || r.h > N )
			continue;	// can't happen in a valid map
		rects.push_back( r );
	}

	// pack them onto new pages in rows ("shelves"), tallest first
	std::sort( rects.begin(), rects.end(), []( const moveRect_t &a, const moveRect_t &b ) {
		return a.h != b.h ? a.h > b.h : a.surf < b.surf;
	} );
	int page = bspPages, shelfX = 0, shelfY = 0, shelfH = 0;
	for ( const moveRect_t &r : rects ) {
		if ( shelfX + r.w > N ) {	// row full: start the next one
			shelfY += shelfH;
			shelfX = 0;
			shelfH = 0;
		}
		if ( shelfY + r.h > N ) {	// page full: start the next one
			page++;
			shelfX = shelfY = shelfH = 0;
		}
		// new coordinate = old * scale + d (in pixels of a 128 page), so that the old
		// block's corner lands just inside the border of the new spot
		dgLightmapMove m;
		m.surf = r.surf;
		m.page = page;
		m.dx = shelfX + DEVOGI_MOVE_PAD - r.x0 * r.scale;
		m.dy = shelfY + DEVOGI_MOVE_PAD - r.y0 * r.scale;
		m.scale = r.scale;
		moves.push_back( m );

		// its old light goes along (enlarged with it), border included
		if ( srcOut.size() < (size_t)( page + 1 ) * N * N * 3 )
			srcOut.resize( (size_t)( page + 1 ) * N * N * 3, 0 );
		const int from = scene.surfs[r.surf].lightmapNum[0];
		for ( int y = 0; y < r.h; y++ ) {
			const int sy = (int)floorf( ( y + 0.5f - DEVOGI_MOVE_PAD ) / r.scale ) + r.y0;
			for ( int x = 0; x < r.w; x++ ) {
				const int sx = (int)floorf( ( x + 0.5f - DEVOGI_MOVE_PAD ) / r.scale ) + r.x0;
				if ( sx < 0 || sy < 0 || sx >= N || sy >= N )
					continue;
				int ux = sx, uy = sy;
				// a surface that was packed against another one: its border pixels there may
				// hold the neighbour's light; it takes its own nearest pixel instead (else the
				// old light it is matched against would pick up the neighbour's)
				if ( packedTight[r.surf] && owner[( (size_t)from * N + sy ) * N + sx] != r.surf ) {
					int best = 99;
					for ( int dy = -2; dy <= 2; dy++ )
						for ( int dx = -2; dx <= 2; dx++ ) {
							const int xx = sx + dx, yy = sy + dy;
							if ( xx < 0 || yy < 0 || xx >= N || yy >= N || dx * dx + dy * dy >= best )
								continue;
							if ( owner[( (size_t)from * N + yy ) * N + xx] == r.surf ) {
								best = dx * dx + dy * dy;
								ux = xx; uy = yy;
							}
						}
				}
				memcpy( &srcOut[( ( (size_t)page * N + shelfY + y ) * N + shelfX + x ) * 3],
					&src[( ( (size_t)from * N + uy ) * N + ux ) * 3], 3 );
			}
		}
		shelfX += r.w;
		shelfH = Q_max( shelfH, r.h );
	}
	std::sort( moves.begin(), moves.end(), []( const dgLightmapMove &a, const dgLightmapMove &b ) { return a.surf < b.surf; } );

	// move them in our copy of the geometry
	std::vector<char> shifted( scene.verts.size(), 0 );
	for ( const dgLightmapMove &m : moves ) {
		scene.surfs[m.surf].lightmapNum[0] = m.page;
		for ( int ti = firstTri[m.surf]; ti < firstTri[m.surf + 1]; ti++ ) {
			for ( int k = 0; k < 3; k++ ) {
				const int v = scene.tris[ti].vert[k];
				if ( shifted[v] )
					continue;
				shifted[v] = 1;
				scene.verts[v].lm[0][0] = scene.verts[v].lm[0][0] * m.scale + m.dx / (float)N;
				scene.verts[v].lm[0][1] = scene.verts[v].lm[0][1] * m.scale + m.dy / (float)N;
			}
		}
	}
	return page + 1;
}

/*
===========================================================================
Bake progress screen

The bake can take a while. While a big step runs, the worker threads do the
work and the calling thread only reports progress to the host: the game
draws a progress screen, the compiler prints a percentage. (The game must
draw from its main thread, which is why the calling thread does it.)
===========================================================================
*/

static bool			gi_progressOn;
static const char	*gi_progressStage = "";
static float		gi_progressBase, gi_progressSpan;
static int			gi_progressLastDraw, gi_progressLastPrint;
static char			gi_progressMap[MAX_QPATH];

static void gi_progress_draw( float stageFrac, bool force ) {
	if ( !gi_progressOn )
		return;
	const float overall = Com_Clamp( 0.0f, 1.0f, gi_progressBase + gi_progressSpan * Com_Clamp( 0.0f, 1.0f, stageFrac ) );
	const int pct = (int)( overall * 100.0f );
	const int now = dg_ms();

	if ( pct / 10 != gi_progressLastPrint / 10 || force ) {
		dg_print( "DevoGI: baking %s: %s %d%%\n", gi_progressMap, gi_progressStage, pct );
		gi_progressLastPrint = pct;
	}

	if ( !force && now - gi_progressLastDraw < 100 )
		return;	// ten updates a second is plenty
	gi_progressLastDraw = now;
	if ( g_host && g_host->progress )
		g_host->progress( gi_progressMap, gi_progressStage, overall, force );
}

// starts a step that covers [base, base + span] of the whole bake (0..1)
static void gi_progress_stage( const char *name, float base, float span ) {
	gi_progressOn = true;
	gi_progressStage = name;
	gi_progressBase = base;
	gi_progressSpan = span;
	gi_progress_draw( 0.0f, true );
}

static void gi_progress_end( void ) {
	if ( gi_progressOn ) {
		gi_progressBase = 1.0f;
		gi_progressSpan = 0.0f;
		gi_progressStage = "done";
		gi_progress_draw( 1.0f, true );
	}
	gi_progressOn = false;
}

/*
===========================================================================
Threads

gi_parallel_for( n, func ) runs func(0) .. func(n-1) on all CPU cores, in
chunks of 256. With report = true the loop is a whole progress step: the
workers take every core and the main thread draws the progress screen.
===========================================================================
*/

template<typename F>
static void gi_parallel_for( int count, F func, bool report = false ) {
	int threads = g_set.threads;
	if ( threads <= 0 )
		threads = (int)std::thread::hardware_concurrency();
	threads = Com_Clampi( 1, 64, threads );

	std::atomic<int> next( 0 ), finished( 0 );
	auto worker = [&]() {
		while ( 1 ) {
			const int start = next.fetch_add( 256 );
			if ( start >= count )
				break;
			const int end = Q_min( count, start + 256 );
			for ( int i = start; i < end; i++ )
				func( i );
			finished.fetch_add( end - start );
		}
	};
	std::vector<std::thread> pool;
	if ( report && gi_progressOn && count > 0 ) {
		for ( int i = 0; i < threads; i++ )
			pool.emplace_back( worker );
		while ( finished.load() < count ) {
			std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) );
			gi_progress_draw( (float)finished.load() / count, false );
		}
	} else {
		for ( int i = 1; i < threads; i++ )
			pool.emplace_back( worker );
		worker();
	}
	for ( std::thread &t : pool )
		t.join();
}

/*
===========================================================================
World-space neighbourhoods

Lightmap pages are a patchwork: two polygons that touch in the world are
usually far apart in the lightmap. If we smoothed in lightmap space, every
polygon would be smoothed on its own and its edges would show as seams.

So all smoothing here works in the *world*: points go into a grid of cubes
(a spatial hash), and "neighbours" are the points within a radius in the
world, whatever polygon they belong to. Only points facing the same way
(and lying in the same plane) are mixed, so light never leaks around
corners.
===========================================================================
*/

struct giSpatialHash {
	float					cell = 1.0f;		// cube size in game units
	std::vector<int>		items;				// item indices, sorted by cube
	std::vector<uint64_t>	slotKey;			// open-addressing table: cube key ...
	std::vector<int>		slotStart;			// ... -> first entry in items
	std::vector<int>		slotCount;			// ... -> number of entries
	size_t					mask = 0;

	// a cube's coordinates packed exactly into 63 bits (21 bits per axis)
	static uint64_t key( int x, int y, int z ) {
		return ( (uint64_t)( x + ( 1 << 20 ) ) << 42 ) | ( (uint64_t)( y + ( 1 << 20 ) ) << 21 ) | (uint64_t)( z + ( 1 << 20 ) );
	}
	static size_t mix( uint64_t k ) {
		k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33;
		return (size_t)k;
	}

	void build( const std::vector<gvec3> &pos, const std::vector<int> &which, float cellSize ) {
		cell = Q_max( 0.5f, cellSize );
		const float inv = 1.0f / cell;
		std::vector<std::pair<uint64_t, int>> keyed( which.size() );
		for ( size_t i = 0; i < which.size(); i++ ) {
			const gvec3 &p = pos[which[i]];
			keyed[i] = std::make_pair( key( (int)floorf( p.x * inv ), (int)floorf( p.y * inv ), (int)floorf( p.z * inv ) ), which[i] );
		}
		std::sort( keyed.begin(), keyed.end() );
		items.resize( keyed.size() );
		size_t distinct = 0;
		for ( size_t i = 0; i < keyed.size(); i++ ) {
			items[i] = keyed[i].second;
			if ( i == 0 || keyed[i].first != keyed[i - 1].first )
				distinct++;
		}
		size_t size = 16;
		while ( size < distinct * 2 )
			size *= 2;
		mask = size - 1;
		slotKey.assign( size, ~0ULL );
		slotStart.assign( size, 0 );
		slotCount.assign( size, 0 );
		for ( size_t i = 0; i < keyed.size(); ) {
			size_t j = i;
			while ( j < keyed.size() && keyed[j].first == keyed[i].first )
				j++;
			size_t s = mix( keyed[i].first ) & mask;
			while ( slotKey[s] != ~0ULL )
				s = ( s + 1 ) & mask;
			slotKey[s] = keyed[i].first;
			slotStart[s] = (int)i;
			slotCount[s] = (int)( j - i );
			i = j;
		}
	}

	// calls f( item ) for everything in the cubes within "radius" of p
	template<typename F>
	void queryRadius( const gvec3 &p, float radius, F f ) const {
		if ( items.empty() )
			return;
		const float inv = 1.0f / cell;
		const int x0 = (int)floorf( ( p.x - radius ) * inv ), x1 = (int)floorf( ( p.x + radius ) * inv );
		const int y0 = (int)floorf( ( p.y - radius ) * inv ), y1 = (int)floorf( ( p.y + radius ) * inv );
		const int z0 = (int)floorf( ( p.z - radius ) * inv ), z1 = (int)floorf( ( p.z + radius ) * inv );
		for ( int z = z0; z <= z1; z++ )
			for ( int y = y0; y <= y1; y++ )
				for ( int x = x0; x <= x1; x++ ) {
					const uint64_t k = key( x, y, z );
					size_t s = mix( k ) & mask;
					while ( slotKey[s] != ~0ULL ) {
						if ( slotKey[s] == k ) {
							for ( int i = slotStart[s]; i < slotStart[s] + slotCount[s]; i++ )
								f( items[i] );
							break;
						}
						s = ( s + 1 ) & mask;
					}
				}
	}

	// calls f( item ) for everything in the 27 cubes around p (radius up to one cube)
	template<typename F>
	void query( const gvec3 &p, F f ) const {
		if ( items.empty() )
			return;
		const float inv = 1.0f / cell;
		const int cx = (int)floorf( p.x * inv ), cy = (int)floorf( p.y * inv ), cz = (int)floorf( p.z * inv );
		for ( int z = cz - 1; z <= cz + 1; z++ )
			for ( int y = cy - 1; y <= cy + 1; y++ )
				for ( int x = cx - 1; x <= cx + 1; x++ ) {
					const uint64_t k = key( x, y, z );
					size_t s = mix( k ) & mask;
					while ( slotKey[s] != ~0ULL ) {
						if ( slotKey[s] == k ) {
							for ( int i = slotStart[s]; i < slotStart[s] + slotCount[s]; i++ )
								f( items[i] );
							break;
						}
						s = ( s + 1 ) & mask;
					}
				}
	}
};

// may two texels share light? same light style, facing the same way, lying in the same plane
static inline bool gi_texels_compatible( const giTexel &a, const giTexel &b, float planeTolerance ) {
	return a.styleValue == b.styleValue
		&& gdot( a.normal, b.normal ) > 0.8f	// up to ~37 degrees apart: blends across bevels and curves
		&& fabsf( gdot( b.pos - a.pos, a.faceNormal ) ) <= planeTolerance;
}

/*
Smooths a per-texel value in world space with a soft (Gaussian-like) falloff.
Used on the traced direct light: it anti-aliases stair-stepped shadow edges and
removes sampling noise, and because it works across polygons, neighbouring
polygons end up with matching light at their shared edge (no seams).
*/
template<typename T>
static void gi_world_smooth( const giBake &bake, const giSpatialHash &hash, std::vector<T> &values, float radius ) {
	std::vector<T> out( values.size() );
	const float aa = 1.0f + Com_Clamp( 0.25f, 4.0f, g_set.aa );
	gi_parallel_for( (int)bake.texels.size(), [&]( int i ) {
		const giTexel &tx = bake.texels[i];
		// a few of its own texels wide: where the lightmap is stretched, a light change
		// squeezed into one long texel shows as a staircase; where a surface got more
		// detail (gi_detail_scales), a smaller radius keeps its shadows crisp
		const float r = Com_Clamp( Q_min( radius, 1.0f ), Q_max( radius, 24.0f ), tx.sizeMax * aa );
		const float r2 = r * r;
		T sum = T();
		float wsum = 0;
		hash.queryRadius( tx.pos, r, [&]( int o ) {
			const giTexel &ot = bake.texels[o];
			const gvec3 d = ot.pos - tx.pos;
			const float d2 = gdot( d, d );
			if ( d2 > r2 || !gi_texels_compatible( tx, ot, r * 0.75f ) )
				return;
			if ( ot.buried && !tx.buried )
				return;	// light from inside a wall must not spread to visible texels
			const float w = 1.0f - d2 / r2;	// soft falloff towards the edge of the radius
			sum += values[o] * w;
			wsum += w;
		} );
		out[i] = wsum > 0 ? sum * ( 1.0f / wsum ) : values[i];
	} );
	values.swap( out );
}

/*
A very wide, soft blur (used to make the live layer's sun bounce pillow soft).
Blurring every texel over a radius of a hundred units or more would take ages,
so it works on a coarse grid: one texel in every 'step' of the lightmap each way
(a few dozen units apart) is blurred over 'spread' in three passes, and every
texel then takes the blend of the grid points near it. Light only spreads along
surfaces facing about the same way (never round a corner onto another wall).
*/
static void gi_wide_soften( const giBake &bake, const std::vector<gvec3> &texelPos, std::vector<gvec3> &values,
	float spread, int step );

/*
The look of the bounce light. Physically right bounce light is very even: it fills
every shade with the same soft glow and the colours of the walls it came off fade
into grey. Two touches make it read: local contrast (a spot brighter than the bounce
light around it gets a bit brighter, a darker one a bit darker, so the level's overall
brightness stays) and stronger colour (the tint a red wall or a green floor gives its
neighbours, pushed further away from grey).
ind holds 4 floats per texel (rgb + ambient occlusion, which is kept).
*/
static void gi_bounce_character( const giBake &bake, const std::vector<gvec3> &texelPos, std::vector<float> &ind, int step ) {
	const float contrast = 0.45f;	// exponent on (spot / its surroundings)
	const float bleed = 1.6f;		// colour, 1 = as traced
	std::vector<gvec3> local( bake.texels.size() );
	for ( size_t i = 0; i < bake.texels.size(); i++ )
		local[i] = gvec3( ind[i * 4], ind[i * 4 + 1], ind[i * 4 + 2] );
	gi_wide_soften( bake, texelPos, local, 160.0f, step );
	gi_parallel_for( (int)bake.texels.size(), [&]( int i ) {
		gvec3 c( ind[i * 4], ind[i * 4 + 1], ind[i * 4 + 2] );
		const float l = gi_luma( c ), around = gi_luma( local[i] );
		if ( l <= 1e-6f )
			return;
		if ( around > 1e-6f )
			// darker spots may get much darker, brighter ones only a little brighter: lifting
			// the sunlit ground outdoors by more washed it out
			c = c * Com_Clamp( 0.55f, 1.2f, powf( l / around, contrast ) );
		const float l2 = gi_luma( c );
		c = gmax( gvec3( l2, l2, l2 ) + ( c - gvec3( l2, l2, l2 ) ) * bleed, gvec3( 0, 0, 0 ) );
		const float l3 = gi_luma( c );
		if ( l3 > 1e-6f )
			c = c * ( l2 / l3 );		// colour only: the brightness stays
		ind[i * 4] = c.x; ind[i * 4 + 1] = c.y; ind[i * 4 + 2] = c.z;
	} );
}

static void gi_wide_soften( const giBake &bake, const std::vector<gvec3> &texelPos, std::vector<gvec3> &values,
	float spread, int step ) {
	step = Q_max( 1, step );
	std::vector<int> coarse;
	for ( size_t i = 0; i < bake.texels.size(); i++ ) {
		const giTexel &tx = bake.texels[i];
		if ( tx.x % step == 0 && tx.y % step == 0 && !tx.buried )
			coarse.push_back( (int)i );
	}
	if ( coarse.empty() )
		return;
	std::vector<int> slot( bake.texels.size(), -1 );
	for ( size_t k = 0; k < coarse.size(); k++ )
		slot[coarse[k]] = (int)k;
	giSpatialHash hash;
	hash.build( texelPos, coarse, spread );

	std::vector<gvec3> cv( coarse.size() ), next( coarse.size() );
	for ( size_t k = 0; k < coarse.size(); k++ )
		cv[k] = values[coarse[k]];
	const float r2 = spread * spread;
	for ( int pass = 0; pass < 3; pass++ ) {
		gi_parallel_for( (int)coarse.size(), [&]( int k ) {
			const giTexel &tx = bake.texels[coarse[k]];
			gvec3 sum;
			float wsum = 0;
			hash.query( tx.pos, [&]( int o ) {
				const giTexel &ot = bake.texels[o];
				const gvec3 d = ot.pos - tx.pos;
				const float d2 = gdot( d, d );
				if ( d2 > r2 || !gi_texels_compatible( tx, ot, spread * 0.5f ) )
					return;
				const float w = 1.0f - d2 / r2;
				sum += cv[slot[o]] * w;
				wsum += w;
			} );
			next[k] = wsum > 0 ? sum * ( 1.0f / wsum ) : cv[k];
		} );
		cv.swap( next );
	}

	// back onto every texel: the blend of the grid points around it (looked up in cubes
	// of that small reach - looking through the wide cubes was the slowest step of a bake)
	const float near = Q_min( spread, 3.0f * step * bake.texelSize + 8.0f );
	const float n2 = near * near;
	giSpatialHash nearHash;
	nearHash.build( texelPos, coarse, near );
	gi_parallel_for( (int)bake.texels.size(), [&]( int i ) {
		const giTexel &tx = bake.texels[i];
		gvec3 sum;
		float wsum = 0;
		nearHash.query( tx.pos, [&]( int o ) {
			const giTexel &ot = bake.texels[o];
			const gvec3 d = ot.pos - tx.pos;
			const float d2 = gdot( d, d );
			if ( d2 > n2 || !gi_texels_compatible( tx, ot, near ) )
				return;
			const float w = 1.0f - d2 / n2 + 1e-3f;
			sum += cv[slot[o]] * w;
			wsum += w;
		} );
		if ( wsum > 0 )
			values[i] = sum * ( 1.0f / wsum );
	} );
}

/*
===========================================================================
Keeping sample points out of walls

A lightmap texel is a little square. Its centre often lands *inside* a
wall or under a trim that sits on the floor: floors are not cut where
detail geometry stands on them, and border texels poke over the edge of
their polygon. A sample point inside geometry sees light from the wrong
side (a bright leaking line) or no light at all (a black edge).

So we look a little way along the surface in four directions. If a ray
hits the *back* of a wall, we are inside it: the point moves out through
that wall into the open, just past its surface.
===========================================================================
*/

/*
Moves one sample point out of walls and away from them (both steps described
below). pos: the point, on its surface; faceNormal: the surface's facing; size:
how big an area the point stands for (a texel's size); surf: its own surface,
which never counts as a wall. Returns 1 if it had to leave a wall, 2 if it was
only padded away from one, 0 if it was fine.
*/
static int gi_fix_point( const giScene &scene, gvec3 &pos, const gvec3 &faceNormal, float size, int surf ) {
	// how close a sample point may come to another surface: more than the 1.5 units that
	// rays skip at their start (DEVOGI_RAY_TMIN), or rays would slip through that surface
	const float margin = DEVOGI_RAY_TMIN + 1.0f;
	int result = 0;
	{
		gvec3 t, b;
		gi_basis( faceNormal, t, b );
		const float s = 0.70710678f;
		const gvec3 dirs[8] = { t, t * -1.0f, b, b * -1.0f,
			( t + b ) * s, ( t - b ) * s, ( b - t ) * s, ( t + b ) * -s };

		// 1. inside a wall: leave it through its nearest side (the closest back face)
		// the corner of a texel is ~0.7 texels away; look a little further for safety
		const float reach = size * 1.0f + 2.0f;
		for ( int pass = 0; pass < 2; pass++ ) {
			const gvec3 o = pos + faceNormal * 0.1f;
			float best = DEVOGI_INF;
			gvec3 bestDir;
			for ( const gvec3 &d : dirs ) {
				giHit hit;
				if ( !gi_trace( scene, o, d, reach, hit, false ) )
					continue;
				const giTri &ht = scene.tris[hit.tri];
				if ( scene.surfs[ht.surf].sky || gdot( ht.n, d ) <= 0 )
					continue;	// a wall's front face: we are outside it, all good
				if ( hit.t < best ) {
					best = hit.t;
					bestDir = d;
				}
			}
			if ( best >= DEVOGI_INF )
				break;
			// step out through it, with a safety margin past its surface
			pos = o + bestDir * ( best + Q_max( margin, size * 0.5f ) ) - faceNormal * 0.1f;
			result = 1;
		}

		/*
		2. Padding: a point right where its ceiling meets a wall (a polygon's edge texels
		sit exactly on that line) is too close to the wall: rays leaving it skip the
		first 1.5 units, slip through the wall and bring back light from the other side
		- a thin bright line along the corner. So the point slides along its own surface
		until it is at least 'margin' away from every wall around it.
		*/
		for ( int pass = 0; pass < 2; pass++ ) {
			const gvec3 o = pos + faceNormal * 0.5f;
			gvec3 push;
			bool close = false;
			for ( const gvec3 &d : dirs ) {
				giHit hit;
				if ( !gi_trace( scene, o, d, margin, hit, false ) )
					continue;
				const giTri &ht = scene.tris[hit.tri];
				if ( scene.surfs[ht.surf].sky || ht.surf == surf )
					continue;
				if ( gdot( ht.n, faceNormal ) > 0.95f )
					continue;	// a surface lying flat in our own plane is not a wall
				push += d * -( margin - hit.t );
				close = true;
			}
			if ( !close )
				break;
			// stay on our own plane: only slide along it
			push = push - faceNormal * gdot( push, faceNormal );
			const float len = sqrtf( gdot( push, push ) );
			if ( len < 1e-3f )
				break;
			const float step = Q_min( len, margin );
			pos += push * ( step / len );
			if ( !result )
				result = 2;
		}
	}
	return result;
}

static void gi_fix_texel_positions( giBake &bake ) {
	std::atomic<int> moved( 0 ), padded( 0 );
	gi_parallel_for( (int)bake.texels.size(), [&]( int i ) {
		giTexel &tx = bake.texels[i];
		const int r = gi_fix_point( bake.scene, tx.pos, tx.faceNormal, tx.size, tx.surf );
		// a texel that starts inside a wall lies where its surface runs on under that wall
		// (or, at a polygon's border, pokes into the next one): whichever way it was pushed
		// out, it may have come out on the far side, in another room or under a ramp
		tx.buried = r == 1;
		if ( r == 1 )
			moved.fetch_add( 1 );
		else if ( r == 2 )
			padded.fetch_add( 1 );
	} );
	dg_print( "DevoGI: moved %d texel sample points out of walls, %d away from corners\n", moved.load(), padded.load() );
}

/*
For every buried texel (see giTexel::buried), the nearest texel of the same
surface that is not buried, searched outwards in the lightmap page; -1 if none
within reach. Its light is copied over at the end of the bake, so the GPU's
texture filtering at a wall's foot blends in this room's light, not the next.
*/
static std::vector<int> gi_buried_sources( const giBake &bake ) {
	std::vector<int> src( bake.texels.size(), -1 );
	const int reach = 12;
	gi_parallel_for( (int)bake.texels.size(), [&]( int i ) {
		const giTexel &tx = bake.texels[i];
		if ( !tx.buried )
			return;
		/*
		The nearest one in the lightmap could lie on the far side of the wall: a floor runs
		on under a curved patch wall into the hollow behind it, which is not solid and often
		open to the sky, so the texels there are bright and sunlit. Copying one of those
		drew a thin sunlit line along the wall's foot. So the candidates are tried nearest
		first in the world, from where the buried point came out (its moved position, on
		the room's side), and the first one it can see is taken; only if none can be seen,
		the nearest.
		*/
		std::vector<std::pair<float, int>> cand;
		for ( int dy = -reach; dy <= reach; dy++ ) {
			for ( int dx = -reach; dx <= reach; dx++ ) {
				if ( dx * dx + dy * dy > reach * reach )
					continue;
				const int x = tx.x + dx, y = tx.y + dy;
				if ( x < 0 || y < 0 || x >= DEVOGI_LM_SIZE || y >= DEVOGI_LM_SIZE )
					continue;
				const int o = bake.owner[( (size_t)tx.page * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x];
				if ( o < 0 || bake.texels[o].buried || bake.texels[o].surf != tx.surf )
					continue;
				const gvec3 d = bake.texels[o].pos - tx.pos;
				cand.push_back( std::make_pair( gdot( d, d ), o ) );
			}
		}
		if ( cand.empty() )
			return;
		std::sort( cand.begin(), cand.end() );
		int best = cand[0].second;
		const gvec3 from = tx.pos + tx.faceNormal * 0.5f;
		for ( size_t c = 0; c < cand.size() && c < 12; c++ ) {
			const gvec3 to = bake.texels[cand[c].second].pos + bake.texels[cand[c].second].faceNormal * 0.5f;
			gvec3 d = to - from;
			const float len = sqrtf( gdot( d, d ) );
			giHit h;
			if ( len < 0.01f || !gi_trace( bake.scene, from, d * ( 1.0f / len ), len, h, true, 0.0f ) ) {
				best = cand[c].second;
				break;
			}
		}
		src[i] = best;
	} );
	return src;
}

/*
===========================================================================
Upsampling the original lightmaps

Used for light styles we don't relight (switchable lamps) and for maps we
can't relight at all: the old 128x128 light is enlarged smoothly, mixing
only texels of the same surface so light never jumps between unrelated
polygons that happen to sit next to each other in the page.
===========================================================================
*/

static void gi_sample_bsp_page( const byte *src, int page, float fx, float fy, float out[3] ) {
	const int N = DEVOGI_BSP_LM_SIZE;
	fx = Com_Clamp( 0.0f, (float)( N - 1 ), fx );
	fy = Com_Clamp( 0.0f, (float)( N - 1 ), fy );
	const int x0 = (int)fx, y0 = (int)fy;
	const int x1 = Q_min( N - 1, x0 + 1 ), y1 = Q_min( N - 1, y0 + 1 );
	const float ax = fx - x0, ay = fy - y0;
	const byte *p00 = src + ( ( page * N + y0 ) * N + x0 ) * 3;
	const byte *p10 = src + ( ( page * N + y0 ) * N + x1 ) * 3;
	const byte *p01 = src + ( ( page * N + y1 ) * N + x0 ) * 3;
	const byte *p11 = src + ( ( page * N + y1 ) * N + x1 ) * 3;
	for ( int c = 0; c < 3; c++ )
		out[c] = ( p00[c] * ( 1 - ax ) + p10[c] * ax ) * ( 1 - ay ) + ( p01[c] * ( 1 - ax ) + p11[c] * ax ) * ay;
}

// which surface owns each texel of the *original* 128x128 pages
static void gi_build_bsp_owner( giBake &bake ) {
	const int saved = gi_lmSize;
	gi_lmSize = DEVOGI_BSP_LM_SIZE;
	std::vector<giTexel> savedTexels;
	savedTexels.swap( bake.texels );
	gi_build_texels( bake );
	bake.bspSurf.assign( bake.owner.size(), -1 );

	// a border texel whose centre is buried in a wall was baked black by q3map2:
	// leave it out, so those dark seams don't get enlarged too
	const giScene &scene = bake.scene;
	std::vector<char> buried( bake.texels.size(), 0 );
	gi_parallel_for( (int)bake.texels.size(), [&]( int i ) {
		const giTexel &tx = bake.texels[i];
		if ( !tx.edge )
			return;
		gvec3 t, b;
		gi_basis( tx.faceNormal, t, b );
		const gvec3 o = tx.pos + tx.faceNormal * 0.25f;
		const gvec3 dirs[5] = { tx.faceNormal, t, t * -1.0f, b, b * -1.0f };
		for ( const gvec3 &d : dirs ) {
			giHit hit;
			if ( gi_trace( scene, o, d, 4.0f, hit, false ) && !scene.surfs[scene.tris[hit.tri].surf].sky
				&& gdot( scene.tris[hit.tri].n, d ) > 0 ) {
				buried[i] = 1;
				return;
			}
		}
	} );

	for ( size_t i = 0; i < bake.owner.size(); i++ )
		if ( bake.owner[i] >= 0 && !buried[bake.owner[i]] )
			bake.bspSurf[i] = bake.texels[bake.owner[i]].surf;
	bake.texels.swap( savedTexels );
	bake.owner.clear();
	gi_lmSize = saved;
}

static void gi_upsample_direct( giBake &bake, const byte *src ) {
	const int N = DEVOGI_BSP_LM_SIZE;
	const float scale = (float)DEVOGI_LM_SIZE / N;
	bake.direct.assign( (size_t)bake.numPages * DEVOGI_LM_SIZE * DEVOGI_LM_SIZE * 3, 0.0f );

	gi_parallel_for( bake.numPages * DEVOGI_LM_SIZE, [&]( int row ) {
		const int page = row / DEVOGI_LM_SIZE;
		const int y = row % DEVOGI_LM_SIZE;
		for ( int x = 0; x < DEVOGI_LM_SIZE; x++ ) {
			const int pix = ( page * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x;
			float *out = &bake.direct[(size_t)pix * 3];
			const float fx = ( x + 0.5f ) / scale - 0.5f;
			const float fy = ( y + 0.5f ) / scale - 0.5f;
			const int owner = bake.owner[pix];
			if ( owner < 0 ) {
				gi_sample_bsp_page( src, page, fx, fy, out );
				continue;
			}
			const int surf = bake.texels[owner].surf;
			const int x0 = (int)floorf( fx ), y0 = (int)floorf( fy );
			const float ax = fx - x0, ay = fy - y0;
			float sum[3] = { 0, 0, 0 }, wsum = 0;
			for ( int j = 0; j < 2; j++ ) {
				for ( int i = 0; i < 2; i++ ) {
					const int sx = Com_Clampi( 0, N - 1, x0 + i ), sy = Com_Clampi( 0, N - 1, y0 + j );
					if ( bake.bspSurf[( page * N + sy ) * N + sx] != surf )
						continue;
					const float w = ( i ? ax : 1 - ax ) * ( j ? ay : 1 - ay ) + 1e-4f;
					const byte *p = src + ( ( page * N + sy ) * N + sx ) * 3;
					sum[0] += p[0] * w; sum[1] += p[1] * w; sum[2] += p[2] * w;
					wsum += w;
				}
			}
			if ( wsum <= 0 ) {
				// nothing of this surface right here: look a bit further (skips buried seams)
				const int cx = (int)( fx + 0.5f ), cy = (int)( fy + 0.5f );
				for ( int j = -2; j <= 2; j++ ) {
					for ( int i = -2; i <= 2; i++ ) {
						const int sx = Com_Clampi( 0, N - 1, cx + i ), sy = Com_Clampi( 0, N - 1, cy + j );
						if ( bake.bspSurf[( page * N + sy ) * N + sx] != surf )
							continue;
						const float w = 1.0f / ( 1.0f + i * i + j * j );
						const byte *p = src + ( ( page * N + sy ) * N + sx ) * 3;
						sum[0] += p[0] * w; sum[1] += p[1] * w; sum[2] += p[2] * w;
						wsum += w;
					}
				}
			}
			if ( wsum > 0 ) {
				out[0] = sum[0] / wsum; out[1] = sum[1] / wsum; out[2] = sum[2] / wsum;
			} else {
				const int sx = Com_Clampi( 0, N - 1, (int)( fx + 0.5f ) ), sy = Com_Clampi( 0, N - 1, (int)( fy + 0.5f ) );
				const byte *p = src + ( ( page * N + sy ) * N + sx ) * 3;
				out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
			}
		}
	} );
}

/*
===========================================================================
Direct light: soft shadows from lamps and the sun

For a point in the world we ask every nearby light "can you see me, and how
much of you?". Lamps are glowing *areas*, not points: we pick sample points
spread evenly across the lamp, and each one that the point can see adds its
share of light. Partly hidden lamps give a soft shadow edge (penumbra).

To keep this fast, every light first gets 4 probe rays. If they all agree
(fully lit or fully shadowed - true for most of the map) we are done; only
points in a penumbra, where the probes disagree, trace the full set.
===========================================================================
*/

// lights sorted into a coarse grid, so each point only looks at lights that can reach it
struct giLightGrid {
	float							cell;
	gvec3							origin;
	int								nx, ny, nz;
	std::vector<std::vector<int>>	cells;
};

static void gi_build_light_grid( giLightGrid &g ) {
	g.cell = 256.0f;
	g.cells.clear();
	g.nx = g.ny = g.nz = 0;
	if ( gi_lights.empty() )
		return;
	gvec3 mins( DEVOGI_INF, DEVOGI_INF, DEVOGI_INF ), maxs( -DEVOGI_INF, -DEVOGI_INF, -DEVOGI_INF );
	for ( const devoLight_t &lt : gi_lights ) {
		const gvec3 r( lt.radius, lt.radius, lt.radius );
		mins = gmin( mins, lt.origin - r );
		maxs = gmax( maxs, lt.origin + r );
	}
	g.origin = mins;
	auto dims = [&]() {
		g.nx = Q_max( 1, (int)ceilf( ( maxs.x - mins.x ) / g.cell ) );
		g.ny = Q_max( 1, (int)ceilf( ( maxs.y - mins.y ) / g.cell ) );
		g.nz = Q_max( 1, (int)ceilf( ( maxs.z - mins.z ) / g.cell ) );
	};
	dims();
	while ( (size_t)g.nx * g.ny * g.nz > 262144 ) {	// keep it small on huge maps
		g.cell *= 2.0f;
		dims();
	}
	g.cells.resize( (size_t)g.nx * g.ny * g.nz );
	for ( int i = 0; i < (int)gi_lights.size(); i++ ) {
		const devoLight_t &lt = gi_lights[i];
		const int x0 = Com_Clampi( 0, g.nx - 1, (int)( ( lt.origin.x - lt.radius - g.origin.x ) / g.cell ) );
		const int y0 = Com_Clampi( 0, g.ny - 1, (int)( ( lt.origin.y - lt.radius - g.origin.y ) / g.cell ) );
		const int z0 = Com_Clampi( 0, g.nz - 1, (int)( ( lt.origin.z - lt.radius - g.origin.z ) / g.cell ) );
		const int x1 = Com_Clampi( 0, g.nx - 1, (int)( ( lt.origin.x + lt.radius - g.origin.x ) / g.cell ) );
		const int y1 = Com_Clampi( 0, g.ny - 1, (int)( ( lt.origin.y + lt.radius - g.origin.y ) / g.cell ) );
		const int z1 = Com_Clampi( 0, g.nz - 1, (int)( ( lt.origin.z + lt.radius - g.origin.z ) / g.cell ) );
		for ( int z = z0; z <= z1; z++ )
			for ( int y = y0; y <= y1; y++ )
				for ( int x = x0; x <= x1; x++ )
					g.cells[( (size_t)z * g.ny + y ) * g.nx + x].push_back( i );
	}
}

/*
How much of a glowing rectangle a point sees (its "form factor", 0..1), exactly,
with Lambert's formula for polygons: for each edge, the angle it spans as seen
from the point, times how much that edge's plane faces the point's normal. Parts
of the rectangle behind the point's surface are cut off first. The light from a
lamp is then strength * pi * formFactor / area - no random samples, so no noise.
*/
static float gi_rect_form_factor( const gvec3 &p, const gvec3 &n, const gvec3 corner[4] ) {
	// keep only the part in front of the point's surface (Sutherland-Hodgman clipping)
	gvec3 poly[8];
	int count = 0;
	for ( int i = 0; i < 4; i++ ) {
		const gvec3 &a = corner[i], &b = corner[( i + 1 ) & 3];
		const float da = gdot( a - p, n ) - 0.01f, db = gdot( b - p, n ) - 0.01f;
		if ( da >= 0 )
			poly[count++] = a;
		if ( ( da >= 0 ) != ( db >= 0 ) )
			poly[count++] = a + ( b - a ) * ( da / ( da - db ) );
	}
	if ( count < 3 )
		return 0.0f;
	float sum = 0;
	for ( int i = 0; i < count; i++ ) {
		const gvec3 a = gnorm( poly[i] - p ), b = gnorm( poly[( i + 1 ) % count] - p );
		const gvec3 c = gcross( a, b );
		const float len = sqrtf( gdot( c, c ) );
		if ( len < 1e-7f )
			continue;
		const float angle = acosf( Com_Clamp( -1.0f, 1.0f, gdot( a, b ) ) );
		sum += angle * gdot( c, n ) / len;
	}
	return Q_min( 1.0f, fabsf( sum ) / 6.2831853f );
}

/*
Direct light arriving at one point. Instead of returning a total, it calls
emit( group, rgb ) for every light group that reaches the point. The full bake
multiplies each group by its calibrated brightness; the calibration step uses
the per-group numbers to work out those brightnesses in the first place.
*/
/*
A soft point light (a flare, see devoLight_t::softRadius): its shadow samples spread
over a disc of its size, facing the spot it lights. The disc makes a shadow's edge
soften in proportion to how far it falls behind what casts it - crisp at the foot
of a pedestal, blurred across the floor further away - like any real lamp.
*/
static inline gvec3 gi_soft_point_target( const devoLight_t &lt, const gvec3 &from, float jx, float jy ) {
	gvec3 et, eb;
	gi_basis( gnorm( lt.origin - from ), et, eb );
	return lt.origin + et * ( jx * 2.0f * lt.softRadius ) + eb * ( jy * 2.0f * lt.softRadius );
}

// the direction (unit, towards the light) of the light an emit() call below hands over:
// set right before each call, on the same thread, for callers that want it (low spec's
// light directions, see gi_lowDirTexel)
static thread_local gvec3 gi_emitDir;

// the point of a light closest to 'p': its glowing rectangle's nearest point, or its origin
static inline gvec3 gi_light_nearest( const devoLight_t &lt, const gvec3 &p ) {
	if ( lt.size > 0 && lt.halfU > 0 ) {
		const gvec3 d = p - lt.rectCentre;
		const float u = Com_Clamp( -lt.halfU, lt.halfU, gdot( d, lt.axisU ) );
		const float v = Com_Clamp( -lt.halfV, lt.halfV, gdot( d, lt.axisV ) );
		return lt.rectCentre + lt.axisU * u + lt.axisV * v;
	}
	return lt.origin;
}

template<typename EMIT>
static void gi_direct_point( const giBake &bake, const giLightGrid &grid, const gvec3 &pos, const gvec3 &normal,
	const gvec3 &faceNormal, uint32_t seed, float footprint, EMIT emit ) {
	const giScene &scene = bake.scene;
	uint32_t rng = gi_hash( seed ^ 0xA5A5A5A5u );
	const gvec3 o = pos + faceNormal * 1.0f;	// start rays just above the surface

	/*
	Anti-aliasing: a texel is a little square, not a point. Every shadow sample starts
	from a different spot inside that square (footprint = its size), so a shadow edge
	crossing the texel shades it partly - smooth edges instead of stair-steps.
	The 4 probe rays start from the texel's 4 quarters, so an edge anywhere inside the
	texel makes them disagree and the texel gets the full set of samples.
	*/
	gvec3 ft, fb;
	gi_basis( faceNormal, ft, fb );
	// the sampling area is r_devoGI_aa texels wide: wider than the texel itself, it acts
	// like a soft filter over the neighbours too, which hides the texel grid completely
	const float fp = footprint * Com_Clamp( 0.25f, 4.0f, g_set.aa );
	auto origin = [&]( float ux, float uy ) -> gvec3 {
		if ( fp <= 0 )
			return o;
		const gvec3 off = ft * ( ux * fp ) + fb * ( uy * fp );
		const float len = sqrtf( gdot( off, off ) );
		if ( len < 0.01f )
			return o;
		// Keep the spread-out start out of the walls next to the texel, and not too close
		// to them either: rays ignore anything in their first DEVOGI_RAY_TMIN units, so a
		// start right in front of a wall would see straight through it.
		const gvec3 dir = off * ( 1.0f / len );
		const float clear = DEVOGI_RAY_TMIN + 0.5f;
		giHit h;
		if ( gi_trace( scene, o, dir, len + clear, h, true ) ) {
			const float keep = Q_min( len, h.t - clear );
			return keep > 0.01f ? o + dir * keep : o;
		}
		return o + off;
	};

	if ( grid.nx ) {
		const int cx = (int)( ( pos.x - grid.origin.x ) / grid.cell );
		const int cy = (int)( ( pos.y - grid.origin.y ) / grid.cell );
		const int cz = (int)( ( pos.z - grid.origin.z ) / grid.cell );
		if ( cx >= 0 && cy >= 0 && cz >= 0 && cx < grid.nx && cy < grid.ny && cz < grid.nz ) {
			for ( int li : grid.cells[( (size_t)cz * grid.ny + cy ) * grid.nx + cx] ) {
				const devoLight_t &lt = gi_lights[li];
				gvec3 L = lt.origin - o;
				const float d2 = gdot( L, L );
				if ( d2 > lt.radius * lt.radius || d2 < 1e-4f )
					continue;
				const float d = sqrtf( d2 );
				L = L * ( 1.0f / d );
				// very close to a big lamp the angles change across it, so no early rejection there
				const bool nearPatch = lt.size > 0 && d < lt.size;
				const float cosR = gdot( normal, L );
				if ( cosR <= 0 && !nearPatch )
					continue;	// the light is behind the surface
				float cosE = 1.0f;
				if ( lt.size > 0 ) {
					cosE = -gdot( lt.normal, L );
					if ( cosE <= 0 && !nearPatch )
						continue;	// we are behind the glowing surface
				}
				// a rough estimate from the lamp's centre, only to skip lights too weak to matter
				const float dd2 = Q_max( d2, lt.size * lt.size * 0.25f + 16.0f );
				if ( !nearPatch && lt.photons * cosR * cosE / dd2 < 0.25f )
					continue;

				// how many shadow samples a penumbra gets: more when we are close to the lamp.
				// Very close to a lamp, light changes fast across a texel: no shortcut there,
				// every texel gets the full set (that was the noise around small coloured lamps).
				int samples = 4;
				bool alwaysFull = false;
				if ( lt.size > 0 ) {
					if ( d < lt.size * 2.0f || d < 48.0f ) { samples = 36; alwaysFull = true; }
					else if ( d < lt.size * 4.0f ) samples = 16;
					else if ( d < lt.size * 8.0f ) samples = 9;
				} else if ( lt.softRadius > 0 ) {
					samples = 16;	// (a flare's soft shadow edges)
				}
				gvec3 et, eb;
				if ( lt.size > 0 )
					gi_basis( lt.normal, et, eb );
				// shadow rays end this close to the lamp: samples on the real glowing
				// rectangle sit just 1 unit off its surface, so only rounding is skipped.
				// (A lamp without a known shape is sampled on a square 4 units out, whose
				// own fixture around it must not shadow it.)
				const bool hasRect = lt.size > 0 && lt.halfU > 0;
				const float emitterClearance = Q_max( lt.clearance, hasRect ? 0.5f : 4.0f + lt.size * 0.25f );

				// one sample: from spot (ux, uy) of the texel to spot (jx, jy) of the lamp
				// (all -0.5..0.5 each way)
				auto lampSample = [&]( float ux, float uy, float jx, float jy, float &sum, float &all, int &vis, int &tested ) {
					gvec3 target = lt.origin;
					if ( hasRect )
						target = lt.rectCentre + lt.normal * 1.0f + lt.axisU * ( jx * 2.0f * lt.halfU ) + lt.axisV * ( jy * 2.0f * lt.halfV );
					else if ( lt.size > 0 )
						target += et * ( jx * lt.size ) + eb * ( jy * lt.size );
					else if ( lt.softRadius > 0 )
						target = gi_soft_point_target( lt, o, jx, jy );
					const gvec3 so = origin( ux, uy );
					gvec3 Ls = target - so;
					const float ds2 = gdot( Ls, Ls );
					if ( ds2 < 1.0f )
						return;
					const float ds = sqrtf( ds2 );
					Ls = Ls * ( 1.0f / ds );
					const float cr = gdot( normal, Ls );
					const float ce = lt.size > 0 ? -gdot( lt.normal, Ls ) : 1.0f;
					if ( cr <= 0 || ce <= 0 )
						return;
					tested++;
					// each sample has its own distance and angles (a lamp is not one point)
					const float contrib = lt.photons * cr * ce / ( Q_max( ds2, 16.0f ) + lt.core2 );
					all += contrib;
					giHit hit;
					if ( ds - emitterClearance <= DEVOGI_RAY_TMIN
						|| !gi_trace( scene, so, Ls, ds - emitterClearance, hit, true, DEVOGI_RAY_TMIN ) ) {
						sum += contrib;
						vis++;
					}
				};

				float sum = 0, all = 0;	// light of the samples that got through / of all of them
				int vis = 0, tested = 0, taken = 0;
				if ( !alwaysFull ) {
					// 4 probes: from the texel's 4 quarters, towards the lamp's 4 quarters
					for ( int s = 0; s < 4; s++, taken++ ) {
						const float qx = ( ( s & 1 ) + gi_rand( rng ) ) * 0.5f - 0.5f;
						const float qy = ( ( s >> 1 ) + gi_rand( rng ) ) * 0.5f - 0.5f;
						const float jx = ( lt.size > 0 || lt.softRadius > 0 ) ? ( ( ( s >> 1 ) ^ 1 ) + gi_rand( rng ) ) * 0.5f - 0.5f : 0.0f;
						const float jy = ( lt.size > 0 || lt.softRadius > 0 ) ? ( ( s & 1 ) + gi_rand( rng ) ) * 0.5f - 0.5f : 0.0f;
						lampSample( qx, qy, jx, jy, sum, all, vis, tested );
					}
				}
				if ( alwaysFull || ( vis > 0 && vis < tested ) ) {
					// a penumbra (or very near the lamp): evenly spread (stratified) samples
					// across both the texel and the lamp; texel spots are shuffled against
					// lamp spots so the two patterns don't line up
					const int strata = (int)ceilf( sqrtf( (float)samples ) );
					const uint32_t shuffle = gi_hash( seed ^ (uint32_t)li );
					for ( int s = 0; s < samples; s++, taken++ ) {
						const int t = (int)( ( (uint32_t)s * 7u + shuffle ) % (uint32_t)samples );
						const float ux = ( ( t % strata ) + gi_rand( rng ) ) / strata - 0.5f;
						const float uy = ( ( ( t / strata ) % strata ) + gi_rand( rng ) ) / strata - 0.5f;
						const float jx = ( lt.size > 0 || lt.softRadius > 0 ) ? ( ( s % strata ) + gi_rand( rng ) ) / strata - 0.5f : 0.0f;
						const float jy = ( lt.size > 0 || lt.softRadius > 0 ) ? ( ( ( s / strata ) % strata ) + gi_rand( rng ) ) / strata - 0.5f : 0.0f;
						lampSample( ux, uy, jx, jy, sum, all, vis, tested );
					}
				}
				if ( sum <= 0 )
					continue;
				if ( hasRect ) {
					// Close to a lamp, the light changes very fast across it, and averaging
					// random samples there gave blotchy, noisy light. So the samples only say
					// how much of the lamp is hidden (sum / all), and the light itself is
					// computed exactly. Unshadowed, the result is perfectly smooth.
					const gvec3 corner[4] = {
						lt.rectCentre - lt.axisU * lt.halfU - lt.axisV * lt.halfV,
						lt.rectCentre + lt.axisU * lt.halfU - lt.axisV * lt.halfV,
						lt.rectCentre + lt.axisU * lt.halfU + lt.axisV * lt.halfV,
						lt.rectCentre - lt.axisU * lt.halfU + lt.axisV * lt.halfV };
					if ( gdot( o - lt.rectCentre, lt.normal ) <= 0 )
						continue;	// behind the glowing surface
					const float rectArea = 4.0f * lt.halfU * lt.halfV;
					const float exact = lt.photons * 3.14159265f * gi_rect_form_factor( o, normal, corner ) / rectArea;
					gi_emitDir = gnorm( gi_light_nearest( lt, o ) - o );
					emit( lt.group, lt.color * ( exact * Q_min( 1.0f, sum / all ) ) );
				} else {
					gi_emitDir = gnorm( gi_light_nearest( lt, o ) - o );
					emit( lt.group, lt.color * ( sum / (float)Q_max( 1, taken ) ) );
				}
			}
		}
	}

	if ( gi_hasSun ) {
		const float cosS = gdot( normal, gi_sunDir );
		if ( cosS > 0 ) {
			// the sun is a small round disc (about 1 degree, see gi_sun_disc): soft sun edges
			gvec3 st, sb;
			gi_basis( gi_sunDir, st, sb );
			// one sample: from spot (ux, uy) of the texel towards spot (jx, jy) of the sun disc
			auto sunVisible = [&]( float ux, float uy, float jx, float jy ) {
				float dx, dy;
				gi_sun_disc( jx, jy, dx, dy );
				const gvec3 dir = gnorm( gi_sunDir + st * dx + sb * dy );
				giHit hit;
				// sunlight arrives if the ray leaves the map or reaches a sky surface
				return !gi_trace( scene, origin( ux, uy ), dir, 16384.0f, hit, false, DEVOGI_RAY_TMIN )
					|| scene.surfs[scene.tris[hit.tri].surf].sky;
			};
			// 4 probes from the texel's corners towards opposite edges of the sun disc
			int visible = 0, samples = 4;
			const float px[4] = { -0.45f, 0.45f, -0.45f, 0.45f }, py[4] = { -0.45f, -0.45f, 0.45f, 0.45f };
			for ( int s = 0; s < 4; s++ )
				visible += sunVisible( px[s], py[s], -px[s], -py[s] ) ? 1 : 0;
			if ( visible > 0 && visible < 4 ) {
				// a shadow edge crosses this texel: 8x8 samples spread over texel and sun
				const int g = 8;
				visible = 0;
				samples = g * g;
				const uint32_t shuffle = gi_hash( seed ^ 0x51ED270Bu );
				for ( int s = 0; s < samples; s++ ) {
					const int t = (int)( ( (uint32_t)s * 13u + shuffle ) % (uint32_t)samples );
					const float ux = ( ( t % g ) + gi_rand( rng ) ) / g - 0.5f;
					const float uy = ( ( t / g ) + gi_rand( rng ) ) / g - 0.5f;
					const float jx = ( ( s % g ) + gi_rand( rng ) ) / g - 0.5f;
					const float jy = ( ( s / g ) + gi_rand( rng ) ) / g - 0.5f;
					visible += sunVisible( ux, uy, jx, jy ) ? 1 : 0;
				}
			}
			if ( visible ) {
				gi_emitDir = gi_sunDir;
				emit( gi_sunGroup, gi_sunColor * ( gi_sunIntensity * cosS * visible / (float)samples ) );
			}
		}
	}
}

/*
===========================================================================
Calibration: how bright should each kind of lamp be?

q3map2 and the shader files give lights in different units, glowing lamp
textures had their light entities removed entirely, and the old lightmap
also holds q3map2's own bounce light. So instead of guessing, we ask the
old lightmap: "how bright did the designers make the places this lamp
lights?"

We take a sample of texels (about 1 in 12), compute how much each light
group would add there at strength 1, and find the strengths that best
reproduce the old lightmap: a least-squares fit, kept positive, and gently
pulled towards one common strength so a lamp type seen in only a few
places can't go wild. Result: every lamp type gets its own, matched
brightness - no more blown-out lamps next to dark ones.
===========================================================================
*/

/*
How close two patches of one shader must be to count as one lamp. The spots of a glow
mask are already whole lights of their own (a door's left and right status light), so
they have to be nearly touching.
*/
static float gi_lamp_link( const devoLight_t &a, const devoLight_t &b ) {
	return Q_max( a.size, b.size ) * 1.5f + ( a.masked && b.masked ? 2.0f : 8.0f );
}

/*
The lamps: neighbouring glowing patches of one shader facing the same way belong
to one lamp (the same rule gi_build_fixtures uses for the live lights). Returns
each light's lamp number, -1 for light entities; 'count' gets the number of lamps.
*/
static std::vector<int> gi_lamp_clusters( int &count ) {
	const int n = (int)gi_lights.size();
	std::vector<int> parent( n );
	for ( int i = 0; i < n; i++ )
		parent[i] = i;
	std::function<int( int )> root = [&]( int i ) { return parent[i] == i ? i : ( parent[i] = root( parent[i] ) ); };
	for ( int i = 0; i < n; i++ ) {
		const devoLight_t &a = gi_lights[i];
		if ( a.shader < 0 )
			continue;
		for ( int j = i + 1; j < n; j++ ) {
			const devoLight_t &b = gi_lights[j];
			if ( b.shader != a.shader || gdot( a.normal, b.normal ) < 0.9f )
				continue;
			const gvec3 d = a.origin - b.origin;
			const float link = gi_lamp_link( a, b );
			if ( gdot( d, d ) > link * link )
				continue;
			parent[root( i )] = root( j );
		}
	}
	std::vector<int> id( n, -1 ), cluster( n, -1 );
	count = 0;
	for ( int i = 0; i < n; i++ ) {
		if ( gi_lights[i].shader < 0 )
			continue;
		const int r = root( i );
		if ( id[r] < 0 )
			id[r] = count++;
		cluster[i] = id[r];
	}
	return cluster;
}

struct giCalibSample {
	float					target;		// old lightmap brightness at this texel
	std::vector<std::pair<int, float>>	parts;	// (group, brightness at strength 1)
	std::vector<std::pair<int, float>>	fixedParts;	// the same for the lights that aren't fitted
};

/*
Coloured light, balanced by how much of one colour comes together.

The fit in gi_calibrate compares brightness only, and the eye (and so the fit) takes a
red light for much darker than a white one of the same strength: a red lamp standing in
for the white light entities the old compile removed ends up several times too strong.
Several of them in one small room drown it in red (mp/duel4), while the same strips
spread through a big one barely show (mp/duel2).

So after the fit, every coloured lamp looks at the surfaces it lights: how much light of
its own colour falls there in all - from itself, from lamps of its type and from any other
light of a similar hue, walls and shadows counted. That level is brought towards
DG_HUE_LEVEL:

    strength *= ( DG_HUE_LEVEL / level ) ^ ( part * colour )

  part    how much of that light comes from lamps of its own type. The lamps that make
          the flood are turned down; a small red button next to them keeps its glow.
  colour  how saturated the lamp is: 0 for white and warm white (never touched), 1 from
          a clear colour on, rising smoothly in between.

Faint lights (below DG_HUE_FAINT_LO, a door's status light) are never turned up: they are
meant to be small. Lights with a fixed strength count, and can be turned down, not up;
fires and the sun count as well but keep their strength (fires have gi_share_fires).

Levels are in lightmap steps (0-255) of the lamp's strongest channel above its weakest,
before lampBoost.
*/
#define DG_HUE_LEVEL	60.0f	// the level lamps of one colour are brought to, together
#define DG_HUE_NEAR		25.0f	// hues up to this far apart (degrees) count as the same colour,
#define DG_HUE_FAR		50.0f	// less and less up to here
#define DG_HUE_LOWEST	0.15f	// a lamp is never turned down further than this
#define DG_HUE_HIGHEST	1.6f	// nor up further than this
#define DG_HUE_FAINT_LO	3.0f	// no turning up at this level and below,
#define DG_HUE_FAINT_HI	12.0f	// in full from here on

// a colour's place on the colour wheel, in degrees (0 red, 120 green, 240 blue)
static float gi_hue( const gvec3 &c ) {
	const float hi = Q_max( c.x, Q_max( c.y, c.z ) ), lo = Q_min( c.x, Q_min( c.y, c.z ) ), d = hi - lo;
	if ( d <= 1e-6f )
		return 0.0f;
	const float h = 60.0f * ( hi == c.x ? ( c.y - c.z ) / d : ( hi == c.y ? 2.0f + ( c.z - c.x ) / d : 4.0f + ( c.x - c.y ) / d ) );
	return h < 0.0f ? h + 360.0f : h;
}

/*
Balances the coloured lamps (see above). 'samples' are the fit's sample points with every
light group's brightness there at strength 1; 'typeOf' gives the lamp type of a group,
'keep' marks the groups with a fixed strength. Changes groupScale.
*/
static void gi_balance_colours( const std::vector<giCalibSample> &samples, const std::vector<int> &typeOf,
	const std::vector<char> &keep, std::vector<float> &groupScale ) {
	const int G = (int)groupScale.size();

	// each group's colour: its lights' mix
	std::vector<gvec3> mix( G );
	for ( const devoLight_t &lt : gi_lights )
		if ( lt.group >= 0 && lt.group < G )
			mix[lt.group] += lt.color * lt.photons;
	std::vector<float> hue( G, 0.0f ), chroma( G, 0.0f ), colour( G, 0.0f );
	bool any = false;
	for ( int g = 0; g < G; g++ ) {
		const float hi = Q_max( mix[g].x, Q_max( mix[g].y, mix[g].z ) ), lo = Q_min( mix[g].x, Q_min( mix[g].y, mix[g].z ) );
		const float luma = gi_luma( mix[g] );
		if ( g == gi_sunGroup || hi <= 0 || luma <= 0 )
			continue;
		hue[g] = gi_hue( mix[g] );
		chroma[g] = ( hi - lo ) / luma;		// brightness -> strongest channel above the weakest
		colour[g] = Com_Clamp( 0.0f, 1.0f, ( 0.6f - lo / hi ) / 0.3f );
		any |= colour[g] > 0;
	}
	if ( !any )
		return;
	auto alike = [&]( int a, int b ) {
		float d = fabsf( hue[a] - hue[b] );
		d = Q_min( d, 360.0f - d );
		return Com_Clamp( 0.0f, 1.0f, ( DG_HUE_FAR - d ) / ( DG_HUE_FAR - DG_HUE_NEAR ) );
	};

	// what falls on the surfaces each lamp lights: all light of its colour, and its type's
	// part of it. Averaged with the square root of the lamp's own light there, so the room
	// counts and not only the bright spot right at the lamp
	std::vector<double> weight( G, 0.0 ), level( G, 0.0 ), ofType( G, 0.0 );
	std::vector<std::pair<int, float>> here;
	for ( const giCalibSample &cs : samples ) {
		here.clear();
		for ( const auto *parts : { &cs.parts, &cs.fixedParts } )
			for ( const auto &p : *parts )
				if ( colour[p.first] > 0 && groupScale[p.first] > 0 )
					here.push_back( std::make_pair( p.first, p.second * groupScale[p.first] * chroma[p.first] ) );
		for ( const auto &a : here ) {
			double all = 0, own = 0;
			for ( const auto &b : here ) {
				const double l = b.second * alike( a.first, b.first );
				all += l;
				if ( typeOf[a.first] == typeOf[b.first] )
					own += l;
			}
			const double w = sqrt( (double)a.second );
			weight[a.first] += w;
			level[a.first] += w * all;
			ofType[a.first] += w * own;
		}
	}

	int down = 0, up = 0;
	float lowest = 1.0f, highest = 1.0f;
	for ( int g = 0; g < G; g++ ) {
		if ( weight[g] <= 0 || level[g] <= 0 || g == gi_fireGroup )
			continue;
		const float lv = (float)( level[g] / weight[g] ), part = (float)( ofType[g] / level[g] );
		float f = powf( DG_HUE_LEVEL / lv, part * colour[g] );
		if ( f > 1.0f )
			f = keep[g] ? 1.0f : 1.0f + ( Q_min( f, DG_HUE_HIGHEST ) - 1.0f )
				* Com_Clamp( 0.0f, 1.0f, ( lv - DG_HUE_FAINT_LO ) / ( DG_HUE_FAINT_HI - DG_HUE_FAINT_LO ) );
		f = Q_max( f, DG_HUE_LOWEST );
		groupScale[g] *= f;
		down += f < 0.95f;
		up += f > 1.05f;
		lowest = Q_min( lowest, f );
		highest = Q_max( highest, f );
	}
	dg_print( "DevoGI: coloured light balanced: %d lamps turned down (the most to %d%%), %d turned up (the most to %d%%)\n",
		down, (int)( lowest * 100.0f + 0.5f ), up, (int)( highest * 100.0f + 0.5f ) );
}

static void gi_calibrate( const giBake &bake, const giLightGrid &grid, const std::vector<float> &origLuma,
	std::vector<float> &groupScale ) {
	/*
	Each lamp gets a group of its own (after the shader groups, the light entities and
	the sun): one lamp type can be used in a brightly lit corridor in one place and as a
	dim accent elsewhere - in the original map, light entities placed by hand made the
	difference, and they are gone from the BSP. The fit runs twice: first per lamp type
	(as one group, as before), then per lamp, pulled towards its type's strength and kept
	within 0.3x to 3x of it.
	*/
	const int baseGroups = gi_fireGroup + 1;
	int numLamps = 0;
	const std::vector<int> lampOf = gi_lamp_clusters( numLamps );
	std::vector<int> typeOf( baseGroups + numLamps );	// group -> the group of its lamp type
	for ( int g = 0; g < baseGroups; g++ )
		typeOf[g] = g;
	gi_groupNames.resize( baseGroups + numLamps );
	for ( size_t i = 0; i < gi_lights.size(); i++ ) {
		if ( lampOf[i] < 0 )
			continue;
		const int g = baseGroups + lampOf[i];
		typeOf[g] = gi_lights[i].shader;
		gi_groupNames[g] = gi_groupNames[gi_lights[i].shader];
		gi_lights[i].group = g;
	}
	gi_numGroups = baseGroups + numLamps;

	const int G = gi_numGroups;
	groupScale.assign( G, 1.0f );

	/*
	Flares (see DG_ExtractLights) are a map's torches, and they stay out of the fit:
	their light entities' light is in the original lightmaps, but so is the glow of
	the lamps around them, and the fit can't tell the two apart - with the flares in
	it, ffa4's glowing columns lost their light to them, and the torches still came
	out dim. So the other lamps are matched to the original as if the flares weren't
	there (as before flares gave light), and the flares get a fixed strength on top:
	as strong as the map's average lamp (8x, the most a lamp type can get, and even 2x
	washed rooms out).
	*/
	/*
	Tiny glows (a door's two status lights, a row of diodes) stay out of it the same
	way. They light too little of the old lightmap to be fitted: the fit would switch
	them off, or worse, make a green diode answer for the light of the whole room.
	*/
	std::vector<char> flareGroup( G, 0 ), flareType( baseGroups, 0 );
	for ( const devoLight_t &lt : gi_lights ) {
		if ( lt.clearance <= 0 && !lt.fixedStrength )
			continue;
		if ( lt.group >= 0 && lt.group < G )
			flareGroup[lt.group] = 1;
		const int type = lt.shader >= 0 ? lt.shader : lt.group;	// (an effect: its own group)
		if ( type >= 0 && type < baseGroups )
			flareType[type] = 1;
	}

	// 1. measure: a stable sample of always-on, non-border texels - one in four, picked by
	// where the texel is in the world, not by its number: moving surfaces in the lightmap
	// renumbers every texel, and a sample picked by number then changed completely and
	// swung lamps with few texels around them by up to 40 %
	std::vector<int> pick;
	for ( int i = 0; i < (int)bake.texels.size(); i++ ) {
		const giTexel &tx = bake.texels[i];
		if ( tx.styleValue != 0 || tx.edge )
			continue;
		const uint32_t h = gi_hash( (uint32_t)(int)floorf( tx.pos.x * 4.0f ) * 73856093u
			^ (uint32_t)(int)floorf( tx.pos.y * 4.0f ) * 19349663u ^ (uint32_t)(int)floorf( tx.pos.z * 4.0f ) * 83492791u
			^ (uint32_t)tx.surf * 2654435761u );
		if ( h % 4u == 0 )
			pick.push_back( i );
	}
	std::vector<giCalibSample> samples( pick.size() );
	gi_parallel_for( (int)pick.size(), [&]( int k ) {
		const int i = pick[k];
		const giTexel &tx = bake.texels[i];
		giCalibSample &cs = samples[k];
		cs.target = origLuma[i];
		gi_direct_point( bake, grid, tx.pos, tx.normal, tx.faceNormal, (uint32_t)i * 2654435761u, 0.0f,
			[&]( int group, const gvec3 &rgb ) {
				if ( group < 0 || group >= G )
					return;
				// (flares: not fitted, see above - only the colour balance looks at them)
				auto &parts = flareGroup[group] ? cs.fixedParts : cs.parts;
				const float l = gi_luma( rgb );
				for ( auto &p : parts )
					if ( p.first == group ) { p.second += l; return; }
				parts.push_back( std::make_pair( group, l ) );
			} );
	}, true );

	// 2. normal equations of the least-squares problem: (A^T A) x = A^T b, for 'map'ped
	// groups (map = typeOf: all lamps of a type as one group; identity: every lamp alone)
	auto normals = [&]( const std::vector<int> &map, int n, std::vector<double> &AtA, std::vector<double> &Atb ) {
		AtA.assign( (size_t)n * n, 0.0 );
		Atb.assign( n, 0.0 );
		std::vector<std::pair<int, float>> parts;
		for ( const giCalibSample &cs : samples ) {
			parts.clear();
			for ( const auto &p : cs.parts ) {
				const int g = map[p.first];
				bool merged = false;
				for ( auto &q : parts )
					if ( q.first == g ) { q.second += p.second; merged = true; break; }
				if ( !merged )
					parts.push_back( std::make_pair( g, p.second ) );
			}
			for ( const auto &p : parts ) {
				Atb[p.first] += cs.target * p.second;
				for ( const auto &q : parts )
					AtA[(size_t)p.first * n + q.first] += (double)p.second * q.second;
			}
		}
	};
	// projected Gauss-Seidel with a gentle pull (ridge) towards 'pull', within [lo, hi]
	auto solve = [&]( const std::vector<double> &AtA, const std::vector<double> &Atb, int n, double ridgeShare,
		const std::vector<double> &pull, const std::vector<double> &lo, const std::vector<double> &hi, std::vector<double> &x, int &used ) {
		double trace = 0;
		used = 0;
		for ( int g = 0; g < n; g++ )
			if ( AtA[(size_t)g * n + g] > 0 ) { trace += AtA[(size_t)g * n + g]; used++; }
		const double ridge = used ? ridgeShare * trace / used : 0.0;
		x = pull;
		for ( int iter = 0; iter < 400; iter++ ) {
			for ( int g = 0; g < n; g++ ) {
				const double diag = AtA[(size_t)g * n + g] + ridge;
				if ( diag <= 0 )
					continue;
				double r = Atb[g] + ridge * pull[g];
				for ( int h = 0; h < n; h++ )
					if ( h != g )
						r -= AtA[(size_t)g * n + h] * x[h];
				x[g] = Com_Clamp( (float)lo[g], (float)hi[g], (float)( r / diag ) );
			}
		}
	};

	// the shared strength (the "prior"): one factor for all light at once
	double sumSS = 0, sumBS = 0;
	for ( const giCalibSample &cs : samples ) {
		double total = 0;
		for ( const auto &p : cs.parts )
			total += p.second;
		sumSS += total * total;
		sumBS += cs.target * total;
	}
	if ( sumSS <= 0 )
		return;	// no light reaches the sampled texels: nothing to calibrate
	const double prior = Q_max( 1e-4, sumBS / sumSS );

	// 3a. per lamp type: never negative, at most 8x the shared strength; 0 is allowed, so
	// something that looked like a lamp but never lit anything in the original is switched off
	std::vector<double> AtA, Atb, typeScale;
	int used = 0;
	normals( typeOf, baseGroups, AtA, Atb );
	solve( AtA, Atb, baseGroups, 0.02, std::vector<double>( baseGroups, prior ), std::vector<double>( baseGroups, 0.0 ),
		std::vector<double>( baseGroups, prior * 8.0 ), typeScale, used );

	// the flares' fixed strength (see above)
	for ( int g = 0; g < baseGroups; g++ )
		if ( flareType[g] )
			typeScale[g] = prior * ( g == gi_fireGroup ? 1.3 : 1.0 );	// (fire a touch brighter)

	// 3b. per lamp: pulled firmly towards its type's strength, within 0.3x to 3x of it
	std::vector<int> identity( G );
	for ( int g = 0; g < G; g++ )
		identity[g] = g;
	std::vector<double> pull( G ), lo( G ), hi( G ), x;
	for ( int g = 0; g < G; g++ ) {
		const double t = typeScale[typeOf[g]];
		pull[g] = t;
		lo[g] = g < baseGroups || flareType[typeOf[g]] ? t : t * 0.3;
		if ( flareType[typeOf[g]] )
			hi[g] = t;		// (each flare as strong as its type)
		hi[g] = g < baseGroups ? t : t * 3.0;
	}
	int usedLamps = 0;
	normals( identity, G, AtA, Atb );
	solve( AtA, Atb, G, 0.1, pull, lo, hi, x, usedLamps );
	int raised = 0, lowered = 0;
	for ( int g = 0; g < G; g++ ) {
		groupScale[g] = (float)x[g];
		if ( g >= baseGroups && typeScale[typeOf[g]] > 0 ) {
			const double r = x[g] / typeScale[typeOf[g]];
			raised += r > 1.25 ? 1 : 0;
			lowered += r < 0.8 ? 1 : 0;
		}
	}
	for ( int g = 0; g < baseGroups; g++ )
		groupScale[g] = (float)typeScale[g];	// (the type groups themselves have no lights now)

	// 4. coloured lamps: by how much light of one colour comes together in a room
	gi_balance_colours( samples, typeOf, flareGroup, groupScale );

	dg_print( "DevoGI: calibrated %d lamp types and %d lamps from %d samples (shared strength x%.3f): %d lamps brighter than their type, %d dimmer\n",
		used, numLamps, (int)samples.size(), prior, raised, lowered );

	// the bake log lists every lamp type and the brightness it got, relative to the
	// shared strength (1.00 = average, 0.00 = switched off): handy to see which lamps work
	std::vector<int> lightsPerType( baseGroups, 0 );
	for ( const devoLight_t &lt : gi_lights )
		if ( lt.group >= 0 && lt.group < G )
			lightsPerType[typeOf[lt.group]]++;
	for ( int g = 0; g < baseGroups; g++ ) {
		const bool sun = g == gi_sunGroup;
		if ( !lightsPerType[g] && !( sun && gi_hasSun ) )
			continue;
		const char *name = sun ? "the sun" : ( g < (int)gi_groupNames.size() ? gi_groupNames[g].c_str() : "?" );
		dg_print( "DevoGI:   %-48s x%.2f  (%d patches)\n", name, typeScale[g] / prior, lightsPerType[g] );
	}
}

/*
===========================================================================
Bounce light (global illumination)

Light that hits a surface bounces on, tinted by the surface's colour. For a
point we shoot rays over the half-sphere above it; wherever a ray lands, the
light already there (times that surface's colour) is light arriving back at
our point. Doing this a few times = a few bounces.

The same rays also measure ambient occlusion: how much nearby geometry
surrounds the point. It keeps corners and crevices pleasantly dark.

Bounce light changes slowly across a surface, so we only gather it at a
grid of points (spaced a few texels apart) and fill in everything else from
the nearest gathered points in world space - fast, smooth and seam-free.
===========================================================================
*/

// light leaving the point where a bounce ray landed (for one light style)
// what a gather sees besides the light computed so far: the sky, glowing surfaces and the
// old vertex light of models. The live layer's sun-bounce chain switches them off, as
// they are already in the layer's other chain (see the bounce stage in DG_Bake).
static bool gi_gatherSky = true, gi_gatherGlow = true, gi_gatherModels = true;

static gvec3 gi_hit_radiance( const giBake &bake, const giHit &hit, int styleValue, const gvec3 &dir ) {
	const giScene &scene = bake.scene;
	const giTri &t = scene.tris[hit.tri];
	const giSurf &s = scene.surfs[t.surf];
	if ( s.sky )
		return styleValue == 0 && gi_gatherSky ? gi_sky_radiance( dir ) : gvec3();	// the open sky

	const giVert &a = scene.verts[t.vert[0]];
	const giVert &b = scene.verts[t.vert[1]];
	const giVert &c = scene.verts[t.vert[2]];
	const float w0 = 1 - hit.u - hit.v, w1 = hit.u, w2 = hit.v;

	// the hit surface's slot that carries the same light style
	int slot = -1;
	for ( int k = 0; k < MAXLIGHTMAPS; k++ ) {
		if ( s.lightmapStyle[k] == styleValue ) {
			slot = k;
			break;
		}
	}
	if ( slot < 0 )
		return gvec3();

	gvec3 L;
	const int page = s.lightmapNum[slot];
	if ( page >= 0 && page < bake.numPages ) {
		// a lightmapped surface: read the light we have computed so far
		const float fx = ( a.lm[slot][0] * w0 + b.lm[slot][0] * w1 + c.lm[slot][0] * w2 ) * DEVOGI_LM_SIZE;
		const float fy = ( a.lm[slot][1] * w0 + b.lm[slot][1] * w1 + c.lm[slot][1] * w2 ) * DEVOGI_LM_SIZE;
		const int x = Com_Clampi( 0, DEVOGI_LM_SIZE - 1, (int)fx );
		const int y = Com_Clampi( 0, DEVOGI_LM_SIZE - 1, (int)fy );
		const float *px = &bake.light[( ( (size_t)page * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x ) * 3];
		L = gvec3( px[0], px[1], px[2] );
	}
	else if ( page == LIGHTMAP_BY_VERTEX && gi_gatherModels ) {
		// a vertex-lit model: use its vertex colours
		L = gvec3( a.color[slot][0] * w0 + b.color[slot][0] * w1 + c.color[slot][0] * w2,
				   a.color[slot][1] * w0 + b.color[slot][1] * w1 + c.color[slot][1] * w2,
				   a.color[slot][2] * w0 + b.color[slot][2] * w1 + c.color[slot][2] * w2 );
	}
	const giShader &sh = scene.shaders[s.shader];
	L = L * sh.albedo;
	// a glowing surface adds its own light, from the texture pixel that was hit
	if ( sh.emitW && styleValue == 0 && gi_gatherGlow ) {
		const float es = a.st[0] * w0 + b.st[0] * w1 + c.st[0] * w2;
		const float et = a.st[1] * w0 + b.st[1] * w1 + c.st[1] * w2;
		L += gi_emit_radiance( sh, es, et );
	}
	return L;
}

/*
Bounce light at one point ("a gather"): rays go out over the half-sphere above the
surface, each brings back the light of whatever it hits, and the average is the
light arriving there. Out of the same rays comes ambient occlusion (how much nearby
geometry surrounds the point). It is done in three steps, so the expensive middle
one can run on the CPU or, in big batches, on the GPU (devogi_gpu.cpp):

  1. gi_gather_rays: make the rays (always the same for the same point and seed)
  2. trace them: gi_trace on the CPU, or DG_GpuTrace for thousands of points at once
  3. gi_gather_shade: turn the hits into light
*/

// one gather to do: where, which way, how many rays, and where the answer goes
struct giGatherJob {
	gvec3		pos, normal, faceNormal;
	int			styleValue;
	uint32_t	seed;
	int			rays;
	bool		sheen;		// add the glossy sheen cone (not for light probes)
	float		*out;		// rgb + ambient occlusion (1 open .. 0 enclosed)
};

static inline int gi_gather_cone_rays( const giGatherJob &job ) {
	const float sheen = Com_Clamp( 0.0f, 0.5f, g_set.sheen );
	return ( sheen > 0 && job.sheen ) ? Q_max( 4, job.rays / 8 ) : 0;
}

// 1. the rays of one gather: job.rays bounce rays, then the sheen cone rays
static void gi_gather_rays( const giGatherJob &job, dgGpuRay *out ) {
	gvec3 t, b;
	gi_basis( job.normal, t, b );
	uint32_t rng = gi_hash( job.seed );
	// rays start just off the flat face (a curved surface's smooth normal could point into
	// its own neighbouring facets)
	const gvec3 o = job.pos + job.faceNormal * 1.0f;
	auto put = [&]( dgGpuRay &r, const gvec3 &d, float tmax ) {
		r.origin[0] = o.x; r.origin[1] = o.y; r.origin[2] = o.z;
		r.dir[0] = d.x; r.dir[1] = d.y; r.dir[2] = d.z;
		r.tmin = DEVOGI_RAY_TMIN;
		r.tmax = tmax;
	};
	for ( int r = 0; r < job.rays; r++ ) {
		// cosine-weighted direction: more rays near the normal, where light counts most
		const float u1 = gi_rand( rng ), u2 = gi_rand( rng );
		const float rr = sqrtf( u1 ), phi = 6.2831853f * u2;
		const float lx = rr * cosf( phi ), ly = rr * sinf( phi ), lz = sqrtf( Q_max( 0.0f, 1.0f - u1 ) );
		gvec3 d = gnorm( t * lx + b * ly + job.normal * lz );
		const float below = gdot( d, job.faceNormal );
		if ( below < 0 )
			d = gnorm( d - job.faceNormal * ( 2.0f * below ) );	// mirrored back above the surface
		put( out[r], d, 8192.0f );
	}
	// the sheen cone: within ~20 degrees of the normal
	const int cone = gi_gather_cone_rays( job );
	for ( int r = 0; r < cone; r++ ) {
		const float u1 = gi_rand( rng ) * 0.12f, u2 = gi_rand( rng );
		const float rr = sqrtf( u1 ), phi = 6.2831853f * u2;
		const gvec3 d = gnorm( t * ( rr * cosf( phi ) ) + b * ( rr * sinf( phi ) ) + job.normal * sqrtf( 1.0f - u1 ) );
		put( out[job.rays + r], d, 1024.0f );
	}
}

// 3. the light of one gather from its traced rays
static void gi_gather_shade( const giBake &bake, const giGatherJob &job, const dgGpuRay *rays, const dgGpuHit *hits ) {
	const giScene &scene = bake.scene;
	const float aoDist = Q_max( 8.0f, g_set.aoDistance );
	auto hitOf = [&]( const dgGpuHit &h ) { giHit g; g.t = h.t; g.tri = h.tri; g.u = h.u; g.v = h.v; return g; };

	gvec3 sum;
	float occlusion = 0;
	for ( int r = 0; r < job.rays; r++ ) {
		if ( hits[r].tri < 0 )
			continue;	// left the map
		const giHit hit = hitOf( hits[r] );
		const giTri &ht = scene.tris[hit.tri];
		const gvec3 d( rays[r].dir[0], rays[r].dir[1], rays[r].dir[2] );
		const bool sky = scene.surfs[ht.surf].sky;
		if ( !sky && hit.t < aoDist )
			// near geometry blocks more, far geometry (the other side of a street, a
			// building's far wall) hardly at all: squared, so big open spaces stay open
			{ const float f = 1.0f - hit.t / aoDist; occlusion += f * f; }
		if ( !sky && gdot( ht.n, d ) > 0 )
			continue;	// hit the back of something: no light comes from there
		sum += gi_hit_radiance( bake, hit, job.styleValue, d );
	}
	float *out = job.out;
	const float inv = 1.0f / job.rays;
	out[0] = sum.x * inv;
	out[1] = sum.y * inv;
	out[2] = sum.z * inv;
	out[3] = 1.0f - occlusion * inv;

	/*
	Baked sheen. Real mirror reflections depend on where you look from, and a lightmap
	stores one colour per spot, so it can't hold them. What it *can* hold is a glossy
	hint: a narrow cone of rays straight out from the surface picks up the faces right
	in front of it, and a small share of that is mixed in - so a floor in front of a
	bright wall, or a wall facing a red one, gets that faint, polished pick-up.
	(The renderer's cubemaps, r_cubeMapping, are the real view-dependent reflections.)
	*/
	const int coneRays = gi_gather_cone_rays( job );
	if ( coneRays ) {
		const float sheen = Com_Clamp( 0.0f, 0.5f, g_set.sheen );
		gvec3 cone;
		int got = 0;
		for ( int r = job.rays; r < job.rays + coneRays; r++ ) {
			if ( hits[r].tri < 0 )
				continue;
			const giHit hit = hitOf( hits[r] );
			const giTri &ht = scene.tris[hit.tri];
			const gvec3 d( rays[r].dir[0], rays[r].dir[1], rays[r].dir[2] );
			if ( !scene.surfs[ht.surf].sky && gdot( ht.n, d ) > 0 )
				continue;
			// nearer faces reflect more strongly than far ones
			const float fade = 1.0f / ( 1.0f + hit.t / 256.0f );
			cone += gi_hit_radiance( bake, hit, job.styleValue, d ) * fade;
			got++;
		}
		if ( got ) {
			cone = cone * ( 1.0f / coneRays );
			out[0] = out[0] * ( 1.0f - sheen ) + cone.x * sheen * 2.0f;
			out[1] = out[1] * ( 1.0f - sheen ) + cone.y * sheen * 2.0f;
			out[2] = out[2] * ( 1.0f - sheen ) + cone.z * sheen * 2.0f;
		}
	}
}

// 2 on the CPU: traces the rays of one ray list with gi_trace
static void gi_trace_cpu( const giScene &scene, const dgGpuRay *rays, dgGpuHit *hits, int count, bool anyHit = false ) {
	for ( int r = 0; r < count; r++ ) {
		const gvec3 o( rays[r].origin[0], rays[r].origin[1], rays[r].origin[2] );
		const gvec3 d( rays[r].dir[0], rays[r].dir[1], rays[r].dir[2] );
		giHit hit;
		if ( gi_trace( scene, o, d, rays[r].tmax, hit, anyHit, rays[r].tmin ) ) {
			hits[r].t = hit.t; hits[r].u = hit.u; hits[r].v = hit.v; hits[r].tri = hit.tri;
		} else {
			hits[r].t = rays[r].tmax; hits[r].u = hits[r].v = 0; hits[r].tri = -1;
		}
	}
}

// one gather on the CPU, all three steps
static void gi_gather_point( const giBake &bake, const gvec3 &pos, const gvec3 &normal, const gvec3 &faceNormal,
	int styleValue, uint32_t seed, int rays, float out[4], bool allowSheen = true ) {
	giGatherJob job = { pos, normal, faceNormal, styleValue, seed, rays, allowSheen, out };
	const int total = rays + gi_gather_cone_rays( job );
	static thread_local std::vector<dgGpuRay> rayBuf;
	static thread_local std::vector<dgGpuHit> hitBuf;
	rayBuf.resize( total );
	hitBuf.resize( total );
	gi_gather_rays( job, rayBuf.data() );
	gi_trace_cpu( bake.scene, rayBuf.data(), hitBuf.data(), total );
	gi_gather_shade( bake, job, rayBuf.data(), hitBuf.data() );
}

/*
Many gathers at once. On the GPU, the rays of thousands of points are traced in one
go (a few million rays per batch); on the CPU every point is done on its own. Both
give the same result. Progress is reported for big runs.
*/
static bool gi_gpuActive;	// the GPU tracer is running for this bake
static bool gi_gpuDirect;	// direct light on the GPU too (DG_SetGpuDirect)

void DG_SetGpuDirect( bool on )
{
	gi_gpuDirect = on;
}
static float gi_bounceBlurRadius;	// how wide the bounce light is blurred (gi_blur_grid), in game units

static void gi_gather_many( const giBake &bake, const std::vector<giGatherJob> &jobs, bool report ) {
	if ( !gi_gpuActive ) {
		gi_parallel_for( (int)jobs.size(), [&]( int i ) {
			const giGatherJob &j = jobs[i];
			gi_gather_point( bake, j.pos, j.normal, j.faceNormal, j.styleValue, j.seed, j.rays, j.out, j.sheen );
		}, report );
		return;
	}

	const size_t maxRays = 4u * 1024u * 1024u;		// rays per round trip to the GPU
	std::vector<size_t> first( jobs.size() + 1, 0 );
	for ( size_t i = 0; i < jobs.size(); i++ )
		first[i + 1] = first[i] + jobs[i].rays + gi_gather_cone_rays( jobs[i] );

	std::vector<dgGpuRay> rays;
	std::vector<dgGpuHit> hits;
	size_t start = 0;
	while ( start < jobs.size() ) {
		size_t end = start + 1;
		while ( end < jobs.size() && first[end + 1] - first[start] <= maxRays )
			end++;
		const size_t base = first[start], count = first[end] - base;
		rays.resize( count );
		hits.resize( count );

		gi_parallel_for( (int)( end - start ), [&]( int k ) {
			gi_gather_rays( jobs[start + k], &rays[first[start + k] - base] );
		} );
		if ( !DG_GpuTrace( rays.data(), hits.data(), count, false ) ) {
			// the GPU gave up: this batch and the rest on the CPU
			gi_gpuActive = false;
			gi_parallel_for( (int)( jobs.size() - start ), [&]( int k ) {
				const giGatherJob &j = jobs[start + k];
				gi_gather_point( bake, j.pos, j.normal, j.faceNormal, j.styleValue, j.seed, j.rays, j.out, j.sheen );
			} );
			return;
		}
		gi_parallel_for( (int)( end - start ), [&]( int k ) {
			const size_t at = first[start + k] - base;
			gi_gather_shade( bake, jobs[start + k], &rays[at], &hits[at] );
		} );

		start = end;
		if ( report )
			gi_progress_draw( (float)start / jobs.size(), false );
	}
}

// traces any number of rays, on the GPU when it runs, otherwise on all CPU cores
static void gi_trace_many( const giBake &bake, const dgGpuRay *rays, dgGpuHit *hits, size_t count, bool anyHit ) {
	if ( gi_gpuActive && DG_GpuTrace( rays, hits, count, anyHit ) )
		return;
	gi_gpuActive = false;
	const int chunk = 4096;
	gi_parallel_for( (int)( ( count + chunk - 1 ) / chunk ), [&]( int c ) {
		const size_t first = (size_t)c * chunk;
		const int n = (int)Q_min( (size_t)chunk, count - first );
		gi_trace_cpu( bake.scene, rays + first, hits + first, n, anyHit );
	} );
}

/*
Contact shadows (high spec). The bounce light's own occlusion is measured on the
coarse bounce samples and blurred over tens of units, so small corners, ledges and
the foot of a step lose it. Here every lightmap pixel looks around itself over a
short reach, and what is close by darkens it: the bounce light, the lamps baked into
the live layer and the live sun (through its baked visibility). r_devoGI_ao sets
how strongly.
*/
static void gi_contact_ao( giBake &bake, const giSpatialHash &texelHash, float smoothRadius ) {
	const size_t n = bake.texels.size();
	bake.contact.assign( n, 1.0f );
	const float strength = Com_Clamp( 0.0f, 2.0f, g_set.ao ) * 0.273f;	// ao 1.6 (the default): 0.44
	if ( !n || strength <= 0.0f )
		return;
	// short: a fine dark line where things touch. At 56 units it was a broad grey border
	// along every wall, like cheap screen-space occlusion
	const float reach = 30.0f;		// game units
	const int R = 48;				// rays per lightmap pixel
	const size_t perRound = 1u << 17;
	std::vector<dgGpuRay> rays;
	std::vector<dgGpuHit> hits;
	const giScene &scene = bake.scene;
	for ( size_t first = 0; first < n; first += perRound ) {
		const size_t count = Q_min( perRound, n - first );
		rays.assign( count * R, dgGpuRay() );
		hits.resize( count * R );
		gi_parallel_for( (int)count, [&]( int k ) {
			const giTexel &tx = bake.texels[first + k];
			const gvec3 nrm = tx.faceNormal;
			const gvec3 a = fabsf( nrm.x ) < 0.9f ? gvec3( 1, 0, 0 ) : gvec3( 0, 1, 0 );
			const gvec3 t = gnorm( gcross( a, nrm ) ), b = gcross( nrm, t );
			const gvec3 o = tx.pos + nrm * 1.0f;
			uint32_t h = (uint32_t)( first + k ) * 2654435761u;
			const float rot = ( h >> 8 ) * ( 1.0f / 16777216.0f );
			for ( int r = 0; r < R; r++ ) {
				dgGpuRay &ray = rays[(size_t)k * R + r];
				if ( tx.buried ) {
					ray.tmin = 0; ray.tmax = 0;		// nothing to trace: an empty ray
					ray.dir[2] = 1;
					continue;
				}
				h = h * 1664525u + 1013904223u;
				const float u1 = ( r + ( h >> 8 ) * ( 1.0f / 16777216.0f ) ) / R;
				const float u2 = r * 0.6180339f + rot;
				const float rr = sqrtf( u1 ), phi = 6.2831853f * ( u2 - floorf( u2 ) );
				const gvec3 d = gnorm( t * ( rr * cosf( phi ) ) + b * ( rr * sinf( phi ) ) + nrm * sqrtf( Q_max( 0.0f, 1.0f - u1 ) ) );
				ray.origin[0] = o.x; ray.origin[1] = o.y; ray.origin[2] = o.z;
				ray.tmin = DEVOGI_RAY_TMIN;
				ray.dir[0] = d.x; ray.dir[1] = d.y; ray.dir[2] = d.z;
				ray.tmax = reach;
			}
		} );
		gi_trace_many( bake, rays.data(), hits.data(), rays.size(), false );
		gi_parallel_for( (int)count, [&]( int k ) {
			if ( bake.texels[first + k].buried )
				return;
			float occlusion = 0;
			for ( int r = 0; r < R; r++ ) {
				const dgGpuHit &hit = hits[(size_t)k * R + r];
				if ( hit.tri < 0 || hit.t >= reach || scene.surfs[scene.tris[hit.tri].surf].sky )
					continue;
				// what is right there blocks a lot, what is further away much less (squared):
				// dark right in the corner, fading quickly - not a dim haze over a whole wall
				{ const float f = 1.0f - hit.t / reach; occlusion += f * f; }
			}
			// indoors (no sun reaches the spot) corners darken up to 1.6 times as much: there
			// the light comes from all around and the corners are where it can't get to
			const float sun = first + k < bake.sunVis.size() ? Com_Clamp( 0.0f, 1.0f, bake.sunVis[first + k] ) : 1.0f;
			const float s = strength * ( 1.0f + 0.6f * ( 1.0f - sun ) );
			bake.contact[first + k] = Q_max( 0.12f, 1.0f - s * occlusion / R );
		} );
	}
	// clean edges: the few rays' grain is smoothed over the neighbouring pixels
	gi_world_smooth( bake, texelHash, bake.contact, smoothRadius );
	// how much they darken, for the log
	int below[4] = {};
	double sum = 0;
	for ( size_t i = 0; i < n; i++ ) {
		const float c = bake.contact[i];
		sum += c;
		below[0] += c < 0.9f; below[1] += c < 0.75f; below[2] += c < 0.6f; below[3] += c < 0.45f;
	}
	dg_print( "DevoGI: contact shadows for %d lightmap pixels: average %.2f, below 0.9: %.1f%%, 0.75: %.1f%%, 0.6: %.1f%%, 0.45: %.1f%%\n",
		(int)n, sum / n, 100.0 * below[0] / n, 100.0 * below[1] / n, 100.0 * below[2] / n, 100.0 * below[3] / n );
}

/*
===========================================================================
Direct light on the GPU

The same light as gi_direct_point - the same lights per texel, the same four probe
rays, the same full set of samples in a penumbra, the same exact rectangle formula
and sun disc - but with the rays traced in big batches on the graphics card instead
of one at a time on the processor. That needs the work split into rounds, because a
penumbra is only known once the probes are back:

  1. start points: every texel gets a 3 x 3 grid of start points spread over its
     area, each pulled back from any wall right next to it (gi_direct_point does
     this test for every single sample);
  2. probes: 4 rays per light (the full set right away very close to a lamp) and 4
     towards the sun;
  3. penumbras: where a light's probes disagree, its full set of samples.

emit( texel, group, rgb ) is called once per texel and light, like gi_direct_point's.
===========================================================================
*/
template<typename EMIT>
static void gi_direct_gpu( const giBake &bake, const giLightGrid &grid, EMIT emit ) {
	const giScene &scene = bake.scene;
	const int numTexels = (int)bake.texels.size();
	const float aa = Com_Clamp( 0.25f, 4.0f, g_set.aa );
	const int G = 3;					// start points per texel side
	const int blockTexels = 1024;		// one CPU thread builds the rays of one block
	const int chunkBlocks = 128;		// blocks per GPU batch
	const float pullBack = DEVOGI_RAY_TMIN + 0.5f;

	// one light seen from one texel, while its rays are out
	struct pair_t {
		int		texel;		// in the block
		int		light;
		float	sum, all;	// light of the samples that got through / of all of them
		int		vis, tested, taken;
		bool	full;		// very close to the lamp: the full set from the start
	};
	struct sun_t {
		int		texel;
		float	cosS;
		int		visible, samples;
	};
	// everything one block of texels has in flight
	struct block_t {
		int							first, count;
		std::vector<gvec3>			starts;
		std::vector<uint32_t>		rng;
		std::vector<pair_t>			pairs;
		std::vector<sun_t>			suns;
		std::vector<dgGpuRay>		rays;		// this round's rays
		std::vector<int>			owner;		// ray -> start point / pair / sun entry
		std::vector<float>			contrib;	// lamp ray -> its share of light
		size_t						rayBase;	// where its rays start in the batch
	};

	gvec3 st, sb;
	gi_basis( gi_sunDir, st, sb );

	std::vector<block_t> blocks;
	std::vector<dgGpuRay> batch;
	std::vector<dgGpuHit> hits;

	// gathers every block's rays into one batch, traces it, and hands each block its hits
	auto traceRound = [&]( bool anyHit, const std::function<void( block_t &, const dgGpuHit * )> &useHits ) {
		size_t total = 0;
		for ( block_t &b : blocks ) {
			b.rayBase = total;
			total += b.rays.size();
		}
		batch.resize( total );
		for ( block_t &b : blocks )
			if ( !b.rays.empty() )
				memcpy( &batch[b.rayBase], b.rays.data(), b.rays.size() * sizeof( dgGpuRay ) );
		hits.resize( total );
		if ( total )
			gi_trace_many( bake, batch.data(), hits.data(), total, anyHit );
		gi_parallel_for( (int)blocks.size(), [&]( int bi ) {
			block_t &b = blocks[bi];
			useHits( b, &hits[b.rayBase] );
			b.rays.clear();
			b.owner.clear();
			b.contrib.clear();
		} );
	};

	for ( int chunkFirst = 0; chunkFirst < numTexels; chunkFirst += blockTexels * chunkBlocks ) {
		const int chunkCount = Q_min( blockTexels * chunkBlocks, numTexels - chunkFirst );
		blocks.assign( ( chunkCount + blockTexels - 1 ) / blockTexels, block_t() );
		for ( int bi = 0; bi < (int)blocks.size(); bi++ ) {
			blocks[bi].first = chunkFirst + bi * blockTexels;
			blocks[bi].count = Q_min( blockTexels, chunkFirst + chunkCount - blocks[bi].first );
		}

		// ---- 1. start points, pulled back from any wall right next to the texel ----
		gi_parallel_for( (int)blocks.size(), [&]( int bi ) {
			block_t &b = blocks[bi];
			b.starts.assign( (size_t)b.count * G * G, gvec3() );
			for ( int t = 0; t < b.count; t++ ) {
				const giTexel &tx = bake.texels[b.first + t];
				const gvec3 o = tx.pos + tx.faceNormal * 1.0f;
				gvec3 ft, fb;
				gi_basis( tx.faceNormal, ft, fb );
				const float fp = tx.size * aa;
				for ( int g = 0; g < G * G; g++ ) {
					b.starts[(size_t)t * G * G + g] = o;
					const float ux = ( ( g % G ) + 0.5f ) / G - 0.5f, uy = ( ( g / G ) + 0.5f ) / G - 0.5f;
					const gvec3 off = ft * ( ux * fp ) + fb * ( uy * fp );
					const float len = sqrtf( gdot( off, off ) );
					if ( fp <= 0 || len < 0.01f )
						continue;
					const gvec3 dir = off * ( 1.0f / len );
					dgGpuRay r;
					r.origin[0] = o.x; r.origin[1] = o.y; r.origin[2] = o.z;
					r.dir[0] = dir.x; r.dir[1] = dir.y; r.dir[2] = dir.z;
					r.tmin = 0.01f;
					r.tmax = len + pullBack;
					b.rays.push_back( r );
					b.owner.push_back( t * G * G + g );
				}
			}
		} );
		traceRound( false, [&]( block_t &b, const dgGpuHit *h ) {
			for ( size_t k = 0; k < b.rays.size(); k++ ) {
				const dgGpuRay &r = b.rays[k];
				const gvec3 o( r.origin[0], r.origin[1], r.origin[2] ), dir( r.dir[0], r.dir[1], r.dir[2] );
				const float len = r.tmax - pullBack;
				// the same rule as gi_direct_point: stay a full ray-start distance clear of a wall
				const float keep = h[k].tri >= 0 ? Q_min( len, h[k].t - pullBack ) : len;
				b.starts[b.owner[k]] = keep > 0.01f ? o + dir * keep : o;
			}
		} );

		// one sample of pair 'pi' from spot (ux, uy) of the texel to spot (jx, jy) of the
		// lamp; a ray is queued unless the sample is decided without one
		auto startAt = []( const block_t &b, int t, float ux, float uy ) -> const gvec3 & {
			const int gx = Com_Clampi( 0, 2, (int)( ( ux + 0.5f ) * 3 ) );
			const int gy = Com_Clampi( 0, 2, (int)( ( uy + 0.5f ) * 3 ) );
			return b.starts[(size_t)t * 9 + gy * 3 + gx];
		};
		auto lampSample = [&]( block_t &b, int pi, float ux, float uy, float jx, float jy ) {
			pair_t &p = b.pairs[pi];
			const devoLight_t &lt = gi_lights[p.light];
			const giTexel &tx = bake.texels[b.first + p.texel];
			const bool hasRect = lt.size > 0 && lt.halfU > 0;
			gvec3 target = lt.origin;
			if ( hasRect )
				target = lt.rectCentre + lt.normal * 1.0f + lt.axisU * ( jx * 2.0f * lt.halfU ) + lt.axisV * ( jy * 2.0f * lt.halfV );
			else if ( lt.size > 0 ) {
				gvec3 et, eb;
				gi_basis( lt.normal, et, eb );
				target += et * ( jx * lt.size ) + eb * ( jy * lt.size );
			} else if ( lt.softRadius > 0 ) {
				target = gi_soft_point_target( lt, tx.pos, jx, jy );
			}
			const gvec3 &so = startAt( b, p.texel, ux, uy );
			gvec3 Ls = target - so;
			const float ds2 = gdot( Ls, Ls );
			if ( ds2 < 1.0f )
				return;
			const float ds = sqrtf( ds2 );
			Ls = Ls * ( 1.0f / ds );
			const float cr = gdot( tx.normal, Ls );
			const float ce = lt.size > 0 ? -gdot( lt.normal, Ls ) : 1.0f;
			if ( cr <= 0 || ce <= 0 )
				return;
			p.tested++;
			const float c = lt.photons * cr * ce / ( Q_max( ds2, 16.0f ) + lt.core2 );
			p.all += c;
			const float clearance = Q_max( lt.clearance, hasRect ? 0.5f : 4.0f + lt.size * 0.25f );
			if ( ds - clearance <= DEVOGI_RAY_TMIN ) {
				p.sum += c;
				p.vis++;
				return;
			}
			dgGpuRay r;
			r.origin[0] = so.x; r.origin[1] = so.y; r.origin[2] = so.z;
			r.dir[0] = Ls.x; r.dir[1] = Ls.y; r.dir[2] = Ls.z;
			r.tmin = DEVOGI_RAY_TMIN;
			r.tmax = ds - clearance;
			b.rays.push_back( r );
			b.owner.push_back( pi );
			b.contrib.push_back( c );
		};
		// the full set of samples, evenly spread over texel and lamp (as gi_direct_point)
		auto fullSet = [&]( block_t &b, int pi ) {
			pair_t &p = b.pairs[pi];
			const devoLight_t &lt = gi_lights[p.light];
			const giTexel &tx = bake.texels[b.first + p.texel];
			int samples = 4;
			if ( lt.size > 0 ) {
				const gvec3 L = lt.origin - ( tx.pos + tx.faceNormal );
				const float d = sqrtf( gdot( L, L ) );
				if ( d < lt.size * 2.0f || d < 48.0f ) samples = 36;
				else if ( d < lt.size * 4.0f ) samples = 16;
				else if ( d < lt.size * 8.0f ) samples = 9;
			} else if ( lt.softRadius > 0 ) {
				samples = 16;	// (a flare's soft shadow edges)
			}
			const int strata = (int)ceilf( sqrtf( (float)samples ) );
			const uint32_t shuffle = gi_hash( (uint32_t)( b.first + p.texel ) * 2654435761u ^ (uint32_t)p.light );
			uint32_t &rng = b.rng[p.texel];
			for ( int s = 0; s < samples; s++, b.pairs[pi].taken++ ) {
				const int t = (int)( ( (uint32_t)s * 7u + shuffle ) % (uint32_t)samples );
				const float ux = ( ( t % strata ) + gi_rand( rng ) ) / strata - 0.5f;
				const float uy = ( ( ( t / strata ) % strata ) + gi_rand( rng ) ) / strata - 0.5f;
				const float jx = ( lt.size > 0 || lt.softRadius > 0 ) ? ( ( s % strata ) + gi_rand( rng ) ) / strata - 0.5f : 0.0f;
				const float jy = ( lt.size > 0 || lt.softRadius > 0 ) ? ( ( ( s / strata ) % strata ) + gi_rand( rng ) ) / strata - 0.5f : 0.0f;
				lampSample( b, pi, ux, uy, jx, jy );
			}
		};
		auto sunRay = [&]( block_t &b, int si, float ux, float uy, float jx, float jy ) {
			float dx, dy;
			gi_sun_disc( jx, jy, dx, dy );
			const gvec3 dir = gnorm( gi_sunDir + st * dx + sb * dy );
			const gvec3 &so = startAt( b, b.suns[si].texel, ux, uy );
			dgGpuRay r;
			r.origin[0] = so.x; r.origin[1] = so.y; r.origin[2] = so.z;
			r.dir[0] = dir.x; r.dir[1] = dir.y; r.dir[2] = dir.z;
			r.tmin = DEVOGI_RAY_TMIN;
			r.tmax = 16384.0f;
			b.rays.push_back( r );
			b.owner.push_back( si );
		};
		// sunlight arrives if the ray leaves the map or reaches a sky surface
		auto sunSeen = [&]( const dgGpuHit &h ) {
			return h.tri < 0 || scene.surfs[scene.tris[h.tri].surf].sky;
		};
		auto lampHits = [&]( block_t &b, const dgGpuHit *h ) {
			for ( size_t k = 0; k < b.rays.size(); k++ ) {
				if ( h[k].tri < 0 ) {
					b.pairs[b.owner[k]].sum += b.contrib[k];
					b.pairs[b.owner[k]].vis++;
				}
			}
		};
		auto sunHits = [&]( block_t &b, const dgGpuHit *h ) {
			for ( size_t k = 0; k < b.rays.size(); k++ )
				if ( sunSeen( h[k] ) )
					b.suns[b.owner[k]].visible++;
		};

		// ---- 2. probes: 4 per light (or the full set right by a lamp) ----
		gi_parallel_for( (int)blocks.size(), [&]( int bi ) {
			block_t &b = blocks[bi];
			b.rng.assign( b.count, 0 );
			for ( int t = 0; t < b.count; t++ ) {
				const giTexel &tx = bake.texels[b.first + t];
				if ( tx.styleValue != 0 || !grid.nx )
					continue;	// switchable lamps keep their original light
				b.rng[t] = gi_hash( (uint32_t)( b.first + t ) * 2654435761u ^ 0xA5A5A5A5u );
				const gvec3 o = tx.pos + tx.faceNormal * 1.0f;
				const int cx = (int)( ( tx.pos.x - grid.origin.x ) / grid.cell );
				const int cy = (int)( ( tx.pos.y - grid.origin.y ) / grid.cell );
				const int cz = (int)( ( tx.pos.z - grid.origin.z ) / grid.cell );
				if ( cx < 0 || cy < 0 || cz < 0 || cx >= grid.nx || cy >= grid.ny || cz >= grid.nz )
					continue;
				for ( int li : grid.cells[( (size_t)cz * grid.ny + cy ) * grid.nx + cx] ) {
					// the same tests as gi_direct_point: in reach, in front, strong enough
					const devoLight_t &lt = gi_lights[li];
					gvec3 L = lt.origin - o;
					const float d2 = gdot( L, L );
					if ( d2 > lt.radius * lt.radius || d2 < 1e-4f )
						continue;
					const float d = sqrtf( d2 );
					L = L * ( 1.0f / d );
					const bool nearPatch = lt.size > 0 && d < lt.size;
					const float cosR = gdot( tx.normal, L );
					if ( cosR <= 0 && !nearPatch )
						continue;
					float cosE = 1.0f;
					if ( lt.size > 0 ) {
						cosE = -gdot( lt.normal, L );
						if ( cosE <= 0 && !nearPatch )
							continue;
					}
					const float dd2 = Q_max( d2, lt.size * lt.size * 0.25f + 16.0f );
					if ( !nearPatch && lt.photons * cosR * cosE / dd2 < 0.25f )
						continue;
					pair_t p = { t, li, 0, 0, 0, 0, 0, lt.size > 0 && ( d < lt.size * 2.0f || d < 48.0f ) };
					b.pairs.push_back( p );
					const int pi = (int)b.pairs.size() - 1;
					if ( p.full ) {
						fullSet( b, pi );
						continue;
					}
					// from the texel's 4 quarters towards the lamp's 4 quarters
					for ( int s = 0; s < 4; s++, b.pairs[pi].taken++ ) {
						const float qx = ( ( s & 1 ) + gi_rand( b.rng[t] ) ) * 0.5f - 0.5f;
						const float qy = ( ( s >> 1 ) + gi_rand( b.rng[t] ) ) * 0.5f - 0.5f;
						const float jx = ( lt.size > 0 || lt.softRadius > 0 ) ? ( ( ( s >> 1 ) ^ 1 ) + gi_rand( b.rng[t] ) ) * 0.5f - 0.5f : 0.0f;
						const float jy = ( lt.size > 0 || lt.softRadius > 0 ) ? ( ( s & 1 ) + gi_rand( b.rng[t] ) ) * 0.5f - 0.5f : 0.0f;
						lampSample( b, pi, qx, qy, jx, jy );
					}
				}
			}
		} );
		traceRound( true, lampHits );

		// the sun's probes: from the texel's corners towards opposite edges of its disc
		if ( gi_hasSun ) {
			gi_parallel_for( (int)blocks.size(), [&]( int bi ) {
				block_t &b = blocks[bi];
				for ( int t = 0; t < b.count; t++ ) {
					const giTexel &tx = bake.texels[b.first + t];
					if ( tx.styleValue != 0 )
						continue;
					const float cosS = gdot( tx.normal, gi_sunDir );
					if ( cosS <= 0 )
						continue;
					b.suns.push_back( { t, cosS, 0, 4 } );
					const float px[4] = { -0.45f, 0.45f, -0.45f, 0.45f }, py[4] = { -0.45f, -0.45f, 0.45f, 0.45f };
					for ( int s = 0; s < 4; s++ )
						sunRay( b, (int)b.suns.size() - 1, px[s], py[s], -px[s], -py[s] );
				}
			} );
			traceRound( false, sunHits );
		}

		// ---- 3. penumbras: where the probes disagree, the full set ----
		gi_parallel_for( (int)blocks.size(), [&]( int bi ) {
			block_t &b = blocks[bi];
			const int n = (int)b.pairs.size();
			for ( int pi = 0; pi < n; pi++ ) {
				const pair_t &p = b.pairs[pi];
				if ( !p.full && p.vis > 0 && p.vis < p.tested )
					fullSet( b, pi );
			}
		} );
		traceRound( true, lampHits );

		if ( gi_hasSun ) {
			gi_parallel_for( (int)blocks.size(), [&]( int bi ) {
				block_t &b = blocks[bi];
				const int g = 8;	// 8 x 8 samples over texel and disc
				for ( int si = 0; si < (int)b.suns.size(); si++ ) {
					sun_t &s = b.suns[si];
					if ( s.visible == 0 || s.visible == 4 )
						continue;
					s.visible = 0;
					s.samples = g * g;
					uint32_t r = gi_hash( (uint32_t)( b.first + s.texel ) * 2654435761u ^ 0x51ED270Bu );
					const uint32_t shuffle = gi_hash( r );
					for ( int k = 0; k < g * g; k++ ) {
						const int t = (int)( ( (uint32_t)k * 13u + shuffle ) % (uint32_t)( g * g ) );
						const float ux = ( ( t % g ) + gi_rand( r ) ) / g - 0.5f;
						const float uy = ( ( t / g ) + gi_rand( r ) ) / g - 0.5f;
						const float jx = ( ( k % g ) + gi_rand( r ) ) / g - 0.5f;
						const float jy = ( ( k / g ) + gi_rand( r ) ) / g - 0.5f;
						sunRay( b, si, ux, uy, jx, jy );
					}
				}
			} );
			traceRound( false, sunHits );
		}

		// ---- the light itself (each block owns its texels, so this runs in parallel) ----
		gi_parallel_for( (int)blocks.size(), [&]( int bi ) {
			block_t &b = blocks[bi];
			for ( const pair_t &p : b.pairs ) {
				if ( p.sum <= 0 )
					continue;
				const devoLight_t &lt = gi_lights[p.light];
				const giTexel &tx = bake.texels[b.first + p.texel];
				const gvec3 o = tx.pos + tx.faceNormal * 1.0f;
				if ( lt.size > 0 && lt.halfU > 0 ) {
					// the exact light of the rectangle, times how much of it the samples saw
					const gvec3 corner[4] = {
						lt.rectCentre - lt.axisU * lt.halfU - lt.axisV * lt.halfV,
						lt.rectCentre + lt.axisU * lt.halfU - lt.axisV * lt.halfV,
						lt.rectCentre + lt.axisU * lt.halfU + lt.axisV * lt.halfV,
						lt.rectCentre - lt.axisU * lt.halfU + lt.axisV * lt.halfV };
					if ( gdot( o - lt.rectCentre, lt.normal ) <= 0 )
						continue;	// behind the glowing surface
					const float rectArea = 4.0f * lt.halfU * lt.halfV;
					const float exact = lt.photons * 3.14159265f * gi_rect_form_factor( o, tx.normal, corner ) / rectArea;
					gi_emitDir = gnorm( gi_light_nearest( lt, o ) - o );
					emit( b.first + p.texel, lt.group, lt.color * ( exact * Q_min( 1.0f, p.sum / p.all ) ) );
				} else {
					gi_emitDir = gnorm( gi_light_nearest( lt, tx.pos + tx.faceNormal * 1.0f ) - ( tx.pos + tx.faceNormal * 1.0f ) );
					emit( b.first + p.texel, lt.group, lt.color * ( p.sum / (float)Q_max( 1, p.taken ) ) );
				}
			}
			for ( const sun_t &s : b.suns )
				if ( s.visible ) {
					gi_emitDir = gi_sunDir;
					emit( b.first + s.texel, gi_sunGroup, gi_sunColor * ( gi_sunIntensity * s.cosS * s.visible / (float)s.samples ) );
				}
		} );

		gi_progress_draw( (float)( chunkFirst + chunkCount ) / numTexels, false );
	}
}

/*
Blurring the bounce light. Bounce light is soft by nature, but traced with a
limited number of rays it comes out grainy - so it is blurred, a lot, across the
whole neighbourhood of every sample point. A blur that wide would also mix light
from the other side of a thin wall into a room (two spots on one floor plane
either side of a wall look like neighbours), so two points are only mixed when a
straight line between them is free: light never blurs through walls. The test
rays are traced in big batches (on the GPU when it runs). Three passes of radius R
blur about as much as one pass of 1.7 R, at a third of the cost and memory.
*/
static void gi_blur_grid( const giBake &bake, const std::vector<int> &gridPoints, const std::vector<gvec3> &texelPos,
	std::vector<float> &gathered, float radius, int passes ) {
	if ( gridPoints.empty() || radius <= 0 )
		return;
	giSpatialHash hash;
	hash.build( texelPos, gridPoints, radius );
	const float r2 = radius * radius;

	// the neighbours of every grid point (same kind of surface, within the radius)
	std::vector<std::vector<int>> near( gridPoints.size() );
	std::vector<int> slotOf( bake.texels.size(), -1 );
	for ( size_t k = 0; k < gridPoints.size(); k++ )
		slotOf[gridPoints[k]] = (int)k;
	gi_parallel_for( (int)gridPoints.size(), [&]( int k ) {
		const giTexel &tx = bake.texels[gridPoints[k]];
		hash.query( tx.pos, [&]( int o ) {
			if ( o == gridPoints[k] )
				return;
			const giTexel &ot = bake.texels[o];
			const gvec3 d = ot.pos - tx.pos;
			if ( gdot( d, d ) > r2 || !gi_texels_compatible( tx, ot, radius * 0.5f ) )
				return;
			near[k].push_back( slotOf[o] );
		} );
	} );

	// which of those can see each other (tested once, used for every pass)
	std::vector<size_t> first( gridPoints.size() + 1, 0 );
	for ( size_t k = 0; k < gridPoints.size(); k++ )
		first[k + 1] = first[k] + near[k].size();
	std::vector<char> visible( first.back(), 1 );
	{
		const size_t batchPairs = 4u * 1024u * 1024u;
		std::vector<dgGpuRay> rays;
		std::vector<dgGpuHit> hits;
		size_t start = 0;
		while ( start < gridPoints.size() ) {
			size_t end = start;
			while ( end < gridPoints.size() && first[end + 1] - first[start] <= batchPairs )
				end++;
			if ( end == start )
				end = start + 1;
			const size_t base = first[start], count = first[end] - base;
			rays.resize( count );
			hits.resize( count );
			gi_parallel_for( (int)( end - start ), [&]( int kk ) {
				const size_t k = start + kk;
				const giTexel &a = bake.texels[gridPoints[k]];
				const gvec3 from = a.pos + a.faceNormal * 2.0f;
				for ( size_t j = 0; j < near[k].size(); j++ ) {
					const giTexel &b = bake.texels[gridPoints[near[k][j]]];
					const gvec3 to = b.pos + b.faceNormal * 2.0f;
					gvec3 d = to - from;
					const float len = sqrtf( gdot( d, d ) );
					d = len > 1e-4f ? d * ( 1.0f / len ) : a.faceNormal;
					dgGpuRay &r = rays[first[k] + j - base];
					r.origin[0] = from.x; r.origin[1] = from.y; r.origin[2] = from.z;
					r.dir[0] = d.x; r.dir[1] = d.y; r.dir[2] = d.z;
					r.tmin = 0.05f;
					r.tmax = Q_max( 0.1f, len - 0.25f );
				}
			} );
			gi_trace_many( bake, rays.data(), hits.data(), count, true );
			for ( size_t q = 0; q < count; q++ )
				visible[base + q] = hits[q].tri < 0;
			start = end;
		}
	}

	// the blur itself: a soft, distance-weighted mix of the visible neighbours
	std::vector<float> value( gridPoints.size() * 4 ), next( gridPoints.size() * 4 );
	for ( size_t k = 0; k < gridPoints.size(); k++ )
		memcpy( &value[k * 4], &gathered[(size_t)gridPoints[k] * 4], 4 * sizeof( float ) );
	for ( int pass = 0; pass < passes; pass++ ) {
		gi_parallel_for( (int)gridPoints.size(), [&]( int k ) {
			const giTexel &tx = bake.texels[gridPoints[k]];
			float sum[4] = { value[k * 4], value[k * 4 + 1], value[k * 4 + 2], value[k * 4 + 3] };
			float wsum = 1.0f;
			for ( size_t j = 0; j < near[k].size(); j++ ) {
				if ( !visible[first[k] + j] )
					continue;
				const int o = near[k][j];
				const gvec3 d = bake.texels[gridPoints[o]].pos - tx.pos;
				const float f = 1.0f - gdot( d, d ) / r2;
				const float w = f * f;
				for ( int c = 0; c < 4; c++ )
					sum[c] += value[(size_t)o * 4 + c] * w;
				wsum += w;
			}
			for ( int c = 0; c < 4; c++ )
				next[(size_t)k * 4 + c] = sum[c] / wsum;
		} );
		value.swap( next );
	}
	for ( size_t k = 0; k < gridPoints.size(); k++ )
		memcpy( &gathered[(size_t)gridPoints[k] * 4], &value[k * 4], 4 * sizeof( float ) );
}

// counts the gathers of a bake, so that each starts from random numbers of its own. All of
// them used the same ones: every bounce had the same grain in the same places, and instead
// of evening out from bounce to bounce it added up to one clear pattern
static uint32_t gi_gatherRound = 0;

static void gi_gather( giBake &bake, const giSpatialHash &gridHash, const std::vector<int> &gridPoints,
	const std::vector<gvec3> &texelPos, float radius, int rays ) {
	const size_t n = bake.texels.size();
	std::vector<float> gathered( n * 4, 0.0f );
	const uint32_t round = gi_gatherRound++ * 0x9E3779B9u;

	// 1. gather at the grid points (the expensive part)
	{
		std::vector<giGatherJob> jobs( gridPoints.size() );
		for ( size_t k = 0; k < gridPoints.size(); k++ ) {
			const int i = gridPoints[k];
			const giTexel &tx = bake.texels[i];
			jobs[k] = { tx.pos, tx.normal, tx.faceNormal, tx.styleValue, (uint32_t)i * 9781u + 1u + round, rays, true, &gathered[(size_t)i * 4] };
		}
		gi_gather_many( bake, jobs, true );
	}

	// 1b. blur it, a lot, but never through walls
	gi_blur_grid( bake, gridPoints, texelPos, gathered, gi_bounceBlurRadius, 3 );

	// 2. every texel takes a smooth, distance-weighted mix of the grid points around it in
	// the world. This removes the noise and fills the gaps in one go, across polygons.
	bake.indirect.assign( n * 4, 0.0f );
	const float r2 = radius * radius;
	std::vector<char> lonely( n, 0 );
	gi_parallel_for( (int)n, [&]( int i ) {
		const giTexel &tx = bake.texels[i];
		float sum[4] = { 0, 0, 0, 0 }, wsum = 0;
		gridHash.query( tx.pos, [&]( int o ) {
			const giTexel &ot = bake.texels[o];
			const gvec3 d = ot.pos - tx.pos;
			const float d2 = gdot( d, d );
			if ( d2 > r2 || !gi_texels_compatible( tx, ot, radius * 0.5f ) )
				return;
			const float w = 1.0f - d2 / r2;
			for ( int c = 0; c < 4; c++ )
				sum[c] += gathered[(size_t)o * 4 + c] * w;
			wsum += w;
		} );
		if ( wsum > 0 ) {
			for ( int c = 0; c < 4; c++ )
				bake.indirect[(size_t)i * 4 + c] = sum[c] / wsum;
		} else {
			lonely[i] = 1;	// no grid point nearby (a thin strip): gather it directly below
		}
	} );
	{
		std::vector<giGatherJob> jobs;
		for ( size_t i = 0; i < n; i++ ) {
			if ( !lonely[i] )
				continue;
			const giTexel &tx = bake.texels[i];
			jobs.push_back( { tx.pos, tx.normal, tx.faceNormal, tx.styleValue, (uint32_t)i * 9781u + 1u + round, rays, true, &bake.indirect[i * 4] } );
		}
		gi_gather_many( bake, jobs, false );
	}
}

static bool gi_relit;	// direct light was traced with real shadows (no fake contact darkening needed)

// light = direct + bounce, with ambient occlusion keeping corners dark
/*
How much ambient occlusion darkens bounce light, from the occlusion ao (1 open .. 0
enclosed). The bounce gather already sees the geometry around a spot (a ray that
hits a wall brings that wall's light instead of the sky's), so occlusion on top of
it is only a gentle extra: at r_devoGI_ao 1, a spot half enclosed keeps 75% of its
bounce light. (It used to be ao squared, which left floors next to walls far too
dark - they are almost always near something.)
*/
static inline float gi_ao_factor( float ao ) {
	// ao 1.6 (the default) = 34%: the coarse, wide occlusion only shapes big spaces a
	// little - the close-up darkening of corners comes from the contact shadows
	const float strength = Com_Clamp( 0.0f, 2.0f, g_set.ao ) * 0.21f;	// 70% of the old 0.3: a touch lighter
	return Q_max( 0.0f, 1.0f - strength * ( 1.0f - Com_Clamp( 0.0f, 1.0f, ao ) ) );
}

static void gi_compose( giBake &bake, float intensity ) {
	const float aoDirect = gi_relit ? 0.0f : Com_Clamp( 0.0f, 1.0f, g_set.aoDirect );
	bake.light = bake.direct;
	for ( size_t i = 0; i < bake.texels.size(); i++ ) {
		const giTexel &tx = bake.texels[i];
		float *px = &bake.light[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
		const float ao = Com_Clamp( 0.0f, 1.0f, bake.indirect[i * 4 + 3] );
		const float bounceScale = intensity * gi_ao_factor( ao );
		const float directScale = 1.0f - aoDirect * ( 1.0f - ao );
		px[0] = px[0] * directScale + bake.indirect[i * 4 + 0] * bounceScale;
		px[1] = px[1] * directScale + bake.indirect[i * 4 + 1] * bounceScale;
		px[2] = px[2] * directScale + bake.indirect[i * 4 + 2] * bounceScale;
	}
}

/*
Padding, as texture painting programs do it: the empty pixels around each lightmap island
are filled outward from the island's own edge - every empty pixel copies the one nearest
edge pixel (straight neighbours first, then diagonal), never an average. So the GPU's
texture filtering at a polygon's edge only ever reads that polygon's own light and
shadows: two islands packed close together no longer bleed into each other (that mixing
gave thin bright lines where walls meet floors), and a shadow at an edge carries on past
it instead of fading into a neighbour's light. Used for the light, the sun visibility,
the contact shadows and the light directions alike.

8 pixels wide (two original lightmap texels at 4x): wide enough that the high spec layer,
averaged down to half size, still has 4 pixels of padding.
*/
static void gi_dilate( giBake &bake, std::vector<float> &img, std::vector<char> *filledOut = NULL ) {
	std::vector<char> filled( bake.owner.size() );
	for ( size_t i = 0; i < bake.owner.size(); i++ )
		filled[i] = bake.owner[i] >= 0;
	const int passes = Q_max( 8, 2 * ( DEVOGI_LM_SIZE / DEVOGI_BSP_LM_SIZE ) );
	static const int order[8][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 }, { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 } };
	for ( int pass = 0; pass < passes; pass++ ) {
		std::vector<char> next = filled;
		for ( int p = 0; p < bake.numPages; p++ ) {
			for ( int y = 0; y < DEVOGI_LM_SIZE; y++ ) {
				for ( int x = 0; x < DEVOGI_LM_SIZE; x++ ) {
					const size_t pix = ( (size_t)p * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x;
					if ( filled[pix] )
						continue;
					for ( int k = 0; k < 8; k++ ) {
						const int xx = x + order[k][0], yy = y + order[k][1];
						if ( xx < 0 || yy < 0 || xx >= DEVOGI_LM_SIZE || yy >= DEVOGI_LM_SIZE )
							continue;
						const size_t q = ( (size_t)p * DEVOGI_LM_SIZE + yy ) * DEVOGI_LM_SIZE + xx;
						if ( !filled[q] )
							continue;
						img[pix * 3] = img[q * 3]; img[pix * 3 + 1] = img[q * 3 + 1]; img[pix * 3 + 2] = img[q * 3 + 2];
						next[pix] = 1;
						break;
					}
				}
			}
		}
		filled.swap( next );
	}
	if ( filledOut )
		filledOut->swap( filled );
}

/*
The map's light floor, softly. q3map2 lifted every texel to at least the map's "_minlight"
(Lars: 50), so in the original a corridor no lamp reaches is dim but still visible; ours
was pitch black there. The floor comes back as a soft fill: where our light is 0 it adds
GI_FLOOR_SHARE of the minlight, and it fades out smoothly the brighter our own light is
(lit + fill never goes down as lit goes up), so the shading of lit places stays as it is.
*/
#define GI_FLOOR_SHARE			0.7f
static inline float gi_floor_fill( float lit, float floorLevel ) {
	return floorLevel > 0.0f ? floorLevel * expf( -Q_max( 0.0f, lit ) / floorLevel ) : 0.0f;
}

// worldspawn's "_minlight" (or "minlight"), in lightmap units; 0 when the map has none.
// Worldspawn is the first entity of the BSP's entity text.
static float gi_world_minlight( const byte *fileBase, const dheader_t *header ) {
	const lump_t &le = header->lumps[LUMP_ENTITIES];
	if ( le.filelen <= 0 )
		return 0.0f;
	std::vector<char> text( (const char *)( fileBase + le.fileofs ), (const char *)( fileBase + le.fileofs ) + le.filelen );
	text.push_back( 0 );
	const char *p = text.data();
	const char *token = COM_ParseExt( &p, qtrue );
	if ( token[0] != '{' )
		return 0.0f;
	float minLight = 0.0f;
	while ( 1 ) {
		char key[64];
		token = COM_ParseExt( &p, qtrue );
		if ( !token[0] || token[0] == '}' )
			break;
		Q_strncpyz( key, token, sizeof( key ) );
		token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( !Q_stricmp( key, "_minlight" ) || !Q_stricmp( key, "minlight" ) )
			minLight = Q_max( 0.0f, (float)atof( token ) );
	}
	return minLight;
}

// worldspawn's value for 'want' (the first entity of the BSP's entity text): false if it has none
static bool gi_world_value( const byte *fileBase, const dheader_t *header, const char *want, char *out, int outSize ) {
	const lump_t &le = header->lumps[LUMP_ENTITIES];
	if ( le.filelen <= 0 )
		return false;
	std::vector<char> text( (const char *)( fileBase + le.fileofs ), (const char *)( fileBase + le.fileofs ) + le.filelen );
	text.push_back( 0 );
	const char *p = text.data();
	const char *token = COM_ParseExt( &p, qtrue );
	if ( token[0] != '{' )
		return false;
	while ( 1 ) {
		char key[64];
		token = COM_ParseExt( &p, qtrue );
		if ( !token[0] || token[0] == '}' )
			break;
		Q_strncpyz( key, token, sizeof( key ) );
		token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( !Q_stricmp( key, want ) ) {
			Q_strncpyz( out, token, outSize );
			return true;
		}
	}
	return false;
}

/*
The light guesser: puts back light entities the map compiler removed, where the relit
map is clearly darker than the original level. It only adds light - everything DevoGI
lit (lamps, shader lights, the sun, bounce light, exposure, the light floor) stays
exactly as it is.

1. Per texel, the original lightmap's brightness against ours (after exposure, the
   light floor included): "too dark" is ours below GUESS_DARK of the original and at
   least GUESS_MIN_GAP darker. Such a texel wants GUESS_SHARE of its gap: a slight lift.
   Sunlit texels (more than GUESS_SUNLIT of the sun visible) and sky-lit ones (more than
   GUESS_SKY of their hemisphere is sky) want nothing: the sun or the sky lights them,
   not a missing lamp.
2. The places a light may go: where the original lamps hung. Each light grid point
   stored the direction its strongest light came from; where the lines of several grid
   points cross, a lamp was (lines towards the sun or the sky are daylight and left out).
   A place keeps at least GUESS_WALL from any wall and stays out of the sun and the sky
   (a point that sees either is outdoors: no guessed lights there).
3. One by one: the grid point that sees the most missing light gets a light. Its
   strength is fitted to every texel it reaches with nothing in between (least squares;
   bright texels count as "wants nothing", so it can't brighten what is lit already) and
   held down if it would overshoot; the light it gives is taken off what is missing;
   then the next. At most GUESS_MAX lights, none closer than GUESS_SPACING to another,
   and at most GUESS_PER_ROOM per room (a light may see no more than one other):
   1-2 huge, dim fillers per room: they only lift the darkest corners and never read
   as a lamp of their own.
   Its colour is the original light's colour at that grid point.
4. Every guessed light is a big soft sphere (up to GUESS_SOFT_BIG round, shrunk where walls
   are closer, so its light never starts behind a wall) with a wide core (GUESS_CORE): a
   small, intense one looked like a blemish on the wall. Ray traced like every
   other lamp: walls block it, its soft shadows are baked, it lights the normal-mapped
   texel normal and its direction goes into the baked light directions (normal map and
   parallax relief). Baked only: never live, no lamp mask, no shadows of players, no
   bounce light.
guessLight: per texel, the light added (as shown, after exposure); guessDir: per texel,
the direction it comes from times its brightness. Returns the number of lights.
*/
#define GUESS_SHARE		0.25f		// the share of a dark texel's gap a guessed light gives back (a dim filler)
#define GUESS_DARK		0.7f		// too dark: below this share of the original...
#define GUESS_MIN_GAP	12.0f		// ...and at least this much darker (lightmap units)
#define GUESS_REACH		1024.0f		// a guessed light's reach (it fades out smoothly up to it): a whole room
#define GUESS_SPACING	512.0f		// no two guessed lights closer than this
#define GUESS_MAX		64			// guessed lights per map at most
#define GUESS_PER_ROOM	2			// a room gets at most this many: a new light may see no more than one other
#define GUESS_ROOM		2048.0f		// lights that see each other within this are in the same room
#define GUESS_WALL		12.0f		// a guessed light keeps this far from walls (lamps hang close to them)
#define GUESS_SOFT		12.0f		// while placing: the sphere rays stop short of
#define GUESS_SOFT_BIG	192.0f		// as drawn: a huge soft sphere (as far as the room around it allows)
#define GUESS_CORE		384.0f		// no hot spot closer than this: an even, room-wide glow, never a blot
#define GUESS_STOP		0.02f		// stop when the best place sees less than this share of the first
#define GUESS_SUNLIT	0.05f		// a texel seeing more than this share of the sun is sunlit: it wants nothing

#define GUESS_LINE_MIN	8.0f		// a grid point's directed light at least this bright draws a line
#define GUESS_CROSS_NEAR	512.0f		// lines of grid points this close are crossed with each other
#define GUESS_CROSS		24.0f		// two lines passing this close cross
#define GUESS_CROSS_CELL	16.0f		// the crossings are counted in cells this big
#define GUESS_MIN_VOTES	3			// a lamp's place: at least this many crossings around it
#define GUESS_MERGE		48.0f		// places this close are the same lamp
#define GUESS_SKY		0.04f		// a spot or place seeing more than this share of sky is outdoors

/*
How much sky a spot sees: 64 fixed rays, over the hemisphere around 'normal'
(cosine-spread, for a texel) or over the whole sphere (normal null, for a light's
place). A ray sees sky if it reaches a sky surface or leaves the map.
*/
static float gi_guess_sky_share( const giScene &scene, const gvec3 &pos, const gvec3 *normal ) {
	const int count = 64;
	gvec3 t, b;
	if ( normal )
		gi_basis( *normal, t, b );
	const gvec3 origin = normal ? pos + *normal * 1.0f : pos;
	int seen = 0;
	for ( int k = 0; k < count; k++ ) {
		gvec3 d;
		const float u = ( ( k & 7 ) + 0.5f ) / 8.0f, v = ( ( k >> 3 ) + 0.5f ) / 8.0f;
		if ( normal ) {
			const float r = sqrtf( u ), phi = 6.2831853f * v;
			d = t * ( r * cosf( phi ) ) + b * ( r * sinf( phi ) ) + *normal * sqrtf( Q_max( 0.0f, 1.0f - u ) );
		} else {
			// golden-angle spiral over the sphere
			const float z = 1.0f - 2.0f * ( k + 0.5f ) / count, r = sqrtf( Q_max( 0.0f, 1.0f - z * z ) );
			const float phi = 2.3999632f * k;
			d = gvec3( r * cosf( phi ), r * sinf( phi ), z );
		}
		giHit h;
		if ( !gi_trace( scene, origin, gnorm( d ), 16384.0f, h, false, DEVOGI_RAY_TMIN ) || scene.surfs[scene.tris[h.tri].surf].sky )
			seen++;
	}
	return (float)seen / count;
}

// how much of a guessed light reaches a spot d2 (squared distance) away: 1 at the light,
// falling smoothly to 0 at GUESS_REACH ((1 - d2/r2)^2), so a guessed light has no hard edge
static inline float gi_guess_window( float d2 ) {
	const float r2 = GUESS_REACH * GUESS_REACH;
	if ( d2 >= r2 )
		return 0.0f;
	const float f = 1.0f - d2 / r2;
	return f * f;
}

static int gi_guess_lights( const giBake &bake, const byte *fileBase, const dheader_t *header, const std::vector<float> &origLuma,
	const std::vector<float> &ourLuma, std::vector<gvec3> &guessLight, std::vector<gvec3> &guessDir ) {
	const size_t n = bake.texels.size();
	guessLight.assign( n, gvec3() );
	guessDir.assign( n, gvec3() );
	const lump_t &lg = header->lumps[LUMP_LIGHTGRID];
	const lump_t &la = header->lumps[LUMP_LIGHTARRAY];
	const lump_t &lm = header->lumps[LUMP_MODELS];
	if ( n == 0 || origLuma.size() != n || ourLuma.size() != n || lg.filelen < (int)sizeof( dgrid_t ) || la.filelen < 2
		|| lm.filelen < (int)sizeof( dmodel_t ) )
		return 0;
	const giScene &scene = bake.scene;

	// the light grid, laid out as the engine reads it (R_LoadLightGrid)
	float gs[3] = { 64, 64, 128 };
	{
		char buf[64];
		float v[3];
		if ( gi_world_value( fileBase, header, "gridsize", buf, sizeof( buf ) )
			&& sscanf( buf, "%f %f %f", &v[0], &v[1], &v[2] ) == 3 && v[0] > 0 && v[1] > 0 && v[2] > 0 )
			gs[0] = v[0], gs[1] = v[1], gs[2] = v[2];
	}
	float gorg[3];
	int gb[3];
	{
		const dmodel_t *world = (const dmodel_t *)( fileBase + lm.fileofs );
		for ( int k = 0; k < 3; k++ ) {
			const float lo = LittleFloat( world->mins[k] ), hi = LittleFloat( world->maxs[k] );
			gorg[k] = gs[k] * ceilf( lo / gs[k] );
			gb[k] = (int)( ( gs[k] * floorf( hi / gs[k] ) - gorg[k] ) / gs[k] ) + 1;
			if ( gb[k] <= 0 )
				return 0;
		}
	}
	const dgrid_t *gdata = (const dgrid_t *)( fileBase + lg.fileofs );
	const int numData = lg.filelen / (int)sizeof( dgrid_t );
	const byte *garr = fileBase + la.fileofs;
	const size_t numArr = (size_t)la.filelen / 2;

	// 1. what each texel is missing
	std::vector<float> want( n, 0.0f );
	std::vector<char> usable( n, 0 );
	int dark = 0, sunlit = 0;
	double missing = 0;
	gvec3 lo( 1e30f, 1e30f, 1e30f ), hi( -1e30f, -1e30f, -1e30f );
	for ( size_t i = 0; i < n; i++ ) {
		const giTexel &tx = bake.texels[i];
		if ( tx.styleValue != 0 || tx.buried )
			continue;
		usable[i] = 1;
		lo = gvec3( Q_min( lo.x, tx.pos.x ), Q_min( lo.y, tx.pos.y ), Q_min( lo.z, tx.pos.z ) );
		hi = gvec3( Q_max( hi.x, tx.pos.x ), Q_max( hi.y, tx.pos.y ), Q_max( hi.z, tx.pos.z ) );
		const float o = origLuma[i], u = ourLuma[i];
		// sunlit texels: the sun lights them, not a missing lamp - they want nothing
		// (and, wanting nothing, they also hold down any light that would reach them)
		if ( i < bake.sunVis.size() && bake.sunVis[i] > GUESS_SUNLIT ) {
			sunlit++;
			continue;
		}
		if ( !tx.edge && o - u >= GUESS_MIN_GAP && u < o * GUESS_DARK ) {
			want[i] = GUESS_SHARE * ( o - u );
			dark++;
			missing += want[i] * tx.size * tx.size;
		}
	}
	// sky-lit texels: outdoors in the shade the sky lights them, not a missing lamp -
	// a dark texel that sees the sky wants nothing either
	{
		std::vector<char> skyLit( n, 0 );
		gi_parallel_for( (int)n, [&]( int i ) {
			if ( want[i] > 0 && gi_guess_sky_share( scene, bake.texels[i].pos, &bake.texels[i].faceNormal ) > GUESS_SKY )
				skyLit[i] = 1;
		} );
		int skyCount = 0;
		for ( size_t i = 0; i < n; i++ )
			if ( skyLit[i] ) {
				missing -= want[i] * bake.texels[i].size * bake.texels[i].size;
				want[i] = 0;
				dark--;
				skyCount++;
			}
		dg_print( "DevoGI: light guesser: %d sunlit and %d sky-lit texels left alone\n", sunlit, skyCount );
	}
	if ( !dark ) {
		dg_print( "DevoGI: light guesser: nothing darker than the original, no lights guessed\n" );
		return 0;
	}

	// texels in boxes (for finding what a place sees): 'need' = what the box is missing
	float vs = 128.0f;
	int vd[3];
	for ( ;; ) {
		vd[0] = (int)( ( hi.x - lo.x ) / vs ) + 1;
		vd[1] = (int)( ( hi.y - lo.y ) / vs ) + 1;
		vd[2] = (int)( ( hi.z - lo.z ) / vs ) + 1;
		if ( (double)vd[0] * vd[1] * vd[2] <= 8e6 )
			break;
		vs *= 2.0f;
	}
	const size_t numVox = (size_t)vd[0] * vd[1] * vd[2];
	auto voxOf = [&]( const gvec3 &p ) -> size_t {
		const int x = Com_Clamp( 0, vd[0] - 1, (int)( ( p.x - lo.x ) / vs ) );
		const int y = Com_Clamp( 0, vd[1] - 1, (int)( ( p.y - lo.y ) / vs ) );
		const int z = Com_Clamp( 0, vd[2] - 1, (int)( ( p.z - lo.z ) / vs ) );
		return ( (size_t)z * vd[1] + y ) * vd[0] + x;
	};
	std::vector<float> need( numVox, 0.0f );
	std::vector<int> voxStart( numVox + 1, 0 ), voxTexels;
	std::vector<size_t> texVox( n, 0 );
	for ( size_t i = 0; i < n; i++ ) {
		if ( !usable[i] )
			continue;
		texVox[i] = voxOf( bake.texels[i].pos );
		voxStart[texVox[i] + 1]++;
		need[texVox[i]] += want[i] * bake.texels[i].size * bake.texels[i].size;
	}
	for ( size_t v = 0; v < numVox; v++ )
		voxStart[v + 1] += voxStart[v];
	voxTexels.assign( voxStart[numVox], 0 );
	{
		std::vector<int> fill( voxStart.begin(), voxStart.end() - 1 );
		for ( size_t i = 0; i < n; i++ )
			if ( usable[i] )
				voxTexels[fill[texVox[i]]++] = (int)i;
	}
	// the boxes within reach of p, as a range
	const int vr = (int)ceilf( GUESS_REACH / vs );
	auto forVoxels = [&]( const gvec3 &p, auto &&fn ) {
		const size_t c = voxOf( p );
		const int cx = (int)( c % vd[0] ), cy = (int)( ( c / vd[0] ) % vd[1] ), cz = (int)( c / ( (size_t)vd[0] * vd[1] ) );
		for ( int z = Q_max( 0, cz - vr ); z <= Q_min( vd[2] - 1, cz + vr ); z++ )
			for ( int y = Q_max( 0, cy - vr ); y <= Q_min( vd[1] - 1, cy + vr ); y++ )
				for ( int x = Q_max( 0, cx - vr ); x <= Q_min( vd[0] - 1, cx + vr ); x++ )
					fn( ( (size_t)z * vd[1] + y ) * vd[0] + x, gvec3( lo.x + ( x + 0.5f ) * vs, lo.y + ( y + 0.5f ) * vs, lo.z + ( z + 0.5f ) * vs ) );
	};
	auto scoreOf = [&]( const gvec3 &p ) {
		double s = 0;
		forVoxels( p, [&]( size_t v, const gvec3 &centre ) {
			if ( need[v] > 0 ) {
				const gvec3 d = centre - p;
				s += need[v] * gi_guess_window( gdot( d, d ) );
			}
		} );
		return (float)s;
	};

	/*
	2. the places: where the original lamps hung. Every grid point stored which way its
	strongest light came from; a line from the point that way passes through that lamp.
	Where the lines of several grid points cross, a lamp was - so the lamps go back to
	their old places, not just somewhere in the dark. Lines towards the sun or out to the
	sky are daylight, not a lamp, and are left out; so are grid points far from what is
	missing. Crossings are voted into GUESS_CROSS_CELL cells, and each peak with
	GUESS_MIN_VOTES lines or more (merged within GUESS_MERGE) is a place.
	*/
	struct place_t { gvec3 pos, color; };
	std::vector<place_t> places;
	struct line_t { gvec3 p, d, color; float len, w; int cell[3]; };
	std::vector<line_t> lines;
	{
		struct gp_t { gvec3 p, d, color; float w; int cell[3]; };
		std::vector<gp_t> cand;
		for ( int z = 0; z < gb[2]; z++ )
			for ( int y = 0; y < gb[1]; y++ )
				for ( int x = 0; x < gb[0]; x++ ) {
					const size_t gi = ( (size_t)z * gb[1] + y ) * gb[0] + x;
					if ( gi >= numArr )
						continue;
					const int d = garr[gi * 2] | ( garr[gi * 2 + 1] << 8 );
					if ( d >= numData || gdata[d].styles[0] == LS_LSNONE )
						continue;
					const gvec3 p( gorg[0] + x * gs[0], gorg[1] + y * gs[1], gorg[2] + z * gs[2] );
					if ( p.x < lo.x - GUESS_REACH || p.y < lo.y - GUESS_REACH || p.z < lo.z - GUESS_REACH
						|| p.x > hi.x + GUESS_REACH || p.y > hi.y + GUESS_REACH || p.z > hi.z + GUESS_REACH )
						continue;
					const dgrid_t &s = gdata[d];
					gvec3 c( (float)s.directLight[0][0], (float)s.directLight[0][1], (float)s.directLight[0][2] );
					const float l = gi_luma( c );
					if ( l < GUESS_LINE_MIN )
						continue;
					const float lat = s.latLong[1] * ( 6.2831853f / 256.0f ), lng = s.latLong[0] * ( 6.2831853f / 256.0f );
					const gvec3 dir( cosf( lat ) * sinf( lng ), sinf( lat ) * sinf( lng ), cosf( lng ) );
					cand.push_back( { p, dir, c * ( 1.0f / l ), l, { x, y, z } } );
				}
		std::vector<float> len( cand.size(), 0.0f );
		gi_parallel_for( (int)cand.size(), [&]( int i ) {
			const gp_t &g = cand[i];
			if ( gi_hasSun && gdot( g.d, gi_sunDir ) > 0.96f )
				return;		// the sun's own direction
			if ( scoreOf( g.p ) <= 0 )
				return;		// nothing missing near it
			giHit h;
			if ( !gi_trace( scene, g.p, g.d, 8192.0f, h, false, 1.0f ) || scene.surfs[scene.tris[h.tri].surf].sky )
				return;		// out to the sky: daylight
			if ( h.t < 8.0f )
				return;		// in or against a wall
			len[i] = h.t;
		} );
		for ( size_t i = 0; i < cand.size(); i++ )
			if ( len[i] > 0 ) {
				const gp_t &g = cand[i];
				lines.push_back( { g.p, g.d, g.color, len[i], g.w, { g.cell[0], g.cell[1], g.cell[2] } } );
			}
	}
	{
		// lines by grid point, for finding neighbours
		std::unordered_map<uint64_t, std::vector<int>> byCell;
		auto cellKey = [&]( int x, int y, int z ) { return ( (uint64_t)(uint32_t)x << 42 ) | ( (uint64_t)(uint32_t)y << 21 ) | (uint64_t)(uint32_t)z; };
		for ( size_t i = 0; i < lines.size(); i++ )
			byCell[cellKey( lines[i].cell[0], lines[i].cell[1], lines[i].cell[2] )].push_back( (int)i );
		const int rx = (int)ceilf( GUESS_CROSS_NEAR / gs[0] ), ry = (int)ceilf( GUESS_CROSS_NEAR / gs[1] ), rz = (int)ceilf( GUESS_CROSS_NEAR / gs[2] );
		struct vote_t { gvec3 pos, color; float w; };
		std::vector<std::vector<vote_t>> votesOf( lines.size() );
		gi_parallel_for( (int)lines.size(), [&]( int i ) {
			const line_t &a = lines[i];
			for ( int z = a.cell[2] - rz; z <= a.cell[2] + rz; z++ )
				for ( int y = a.cell[1] - ry; y <= a.cell[1] + ry; y++ )
					for ( int x = a.cell[0] - rx; x <= a.cell[0] + rx; x++ ) {
						if ( x < 0 || y < 0 || z < 0 )
							continue;
						auto it = byCell.find( cellKey( x, y, z ) );
						if ( it == byCell.end() )
							continue;
						for ( int j : it->second ) {
							if ( j <= i )
								continue;
							const line_t &b = lines[j];
							// the closest points of the two lines
							const float dd = gdot( a.d, b.d );
							if ( fabsf( dd ) > 0.94f )
								continue;		// nearly parallel: no clear crossing
							const gvec3 r = a.p - b.p;
							const float e = gdot( a.d, r ), f = gdot( b.d, r ), den = 1.0f - dd * dd;
							const float s = ( dd * f - e ) / den, t = ( f - dd * e ) / den;
							if ( s < 8.0f || t < 8.0f || s > a.len - 8.0f || t > b.len - 8.0f )
								continue;		// behind a grid point, or past the wall its line ends on
							const gvec3 pa = a.p + a.d * s, pb = b.p + b.d * t;
							const gvec3 gap = pa - pb;
							if ( gdot( gap, gap ) > GUESS_CROSS * GUESS_CROSS )
								continue;
							const float w = Q_min( a.w, b.w );
							votesOf[i].push_back( { ( pa + pb ) * 0.5f, ( a.color + b.color ) * ( 0.5f * w ), w } );
						}
					}
		} );
		// the votes in cells; every peak is a place
		struct cell_t { gvec3 pos, color; float w = 0; int count = 0; };
		std::unordered_map<uint64_t, cell_t> cells;
		auto voteKey = [&]( const gvec3 &p, int &x, int &y, int &z ) {
			x = (int)floorf( p.x / GUESS_CROSS_CELL ) + ( 1 << 20 );
			y = (int)floorf( p.y / GUESS_CROSS_CELL ) + ( 1 << 20 );
			z = (int)floorf( p.z / GUESS_CROSS_CELL ) + ( 1 << 20 );
			return cellKey( x, y, z );
		};
		size_t numVotes = 0;
		for ( auto &vs : votesOf ) {
			for ( const vote_t &v : vs ) {
				int x, y, z;
				cell_t &c = cells[voteKey( v.pos, x, y, z )];
				c.pos += v.pos * v.w;
				c.color += v.color;
				c.w += v.w;
				c.count++;
			}
			numVotes += vs.size();
			vs.clear();
			vs.shrink_to_fit();
		}
		std::vector<std::pair<float, uint64_t>> order;
		order.reserve( cells.size() );
		for ( auto &it : cells )
			order.push_back( { it.second.w, it.first } );
		std::sort( order.begin(), order.end(), []( const std::pair<float, uint64_t> &a, const std::pair<float, uint64_t> &b ) {
			return a.first > b.first || ( a.first == b.first && a.second < b.second );
		} );
		for ( const auto &o : order ) {
			const uint64_t k = o.second;
			const int cx = (int)( ( k >> 42 ) & 0x1fffff ), cy = (int)( ( k >> 21 ) & 0x1fffff ), cz = (int)( k & 0x1fffff );
			gvec3 pos, color;
			float w = 0;
			int count = 0;
			for ( int z = cz - 1; z <= cz + 1; z++ )
				for ( int y = cy - 1; y <= cy + 1; y++ )
					for ( int x = cx - 1; x <= cx + 1; x++ ) {
						auto it = cells.find( cellKey( x, y, z ) );
						if ( it == cells.end() )
							continue;
						pos += it->second.pos;
						color += it->second.color;
						w += it->second.w;
						count += it->second.count;
					}
			if ( count < GUESS_MIN_VOTES || w <= 0 )
				continue;
			pos = pos * ( 1.0f / w );
			bool merged = false;
			for ( const place_t &pl : places ) {
				const gvec3 d = pl.pos - pos;
				if ( gdot( d, d ) < GUESS_MERGE * GUESS_MERGE ) {
					merged = true;
					break;
				}
			}
			if ( merged )
				continue;
			const float l = gi_luma( color );
			places.push_back( { pos, l > 1e-4f ? color * ( 1.0f / l ) : gvec3( 1, 1, 1 ) } );
		}
		dg_print( "DevoGI: light guesser: %d grid lines towards lamps, %d crossings, %d places where lamps were\n",
			(int)lines.size(), (int)numVotes, (int)places.size() );
	}
	std::vector<float> score( places.size(), 0.0f );
	gi_parallel_for( (int)places.size(), [&]( int i ) {
		score[i] = scoreOf( places[i].pos );
		if ( score[i] <= 0 )
			return;
		static const gvec3 axes[6] = { gvec3( 1, 0, 0 ), gvec3( -1, 0, 0 ), gvec3( 0, 1, 0 ), gvec3( 0, -1, 0 ), gvec3( 0, 0, 1 ), gvec3( 0, 0, -1 ) };
		for ( const gvec3 &a : axes ) {
			giHit h;
			if ( gi_trace( scene, places[i].pos, a, GUESS_WALL, h, true ) ) {
				score[i] = 0;
				return;
			}
		}
		// no guessed light outdoors: a place that sees the sun or the sky is outside
		if ( gi_hasSun ) {
			giHit h;
			if ( !gi_trace( scene, places[i].pos, gi_sunDir, 16384.0f, h, false ) || scene.surfs[scene.tris[h.tri].surf].sky ) {
				score[i] = 0;
				return;
			}
		}
		if ( gi_guess_sky_share( scene, places[i].pos, nullptr ) > GUESS_SKY )
			score[i] = 0;
	} );

	// 3. one light at a time, where the most is missing
	struct guess_t { gvec3 pos, color; float k; float soft; };
	std::vector<guess_t> lights;
	std::priority_queue<std::pair<float, int>> queue;
	for ( size_t i = 0; i < places.size(); i++ )
		if ( score[i] > 0 )
			queue.push( { score[i], -(int)i } );		// (ties: the lower index first)
	float firstScore = -1;
	std::vector<int> reach;
	std::vector<float> cOf;
	while ( !queue.empty() && (int)lights.size() < GUESS_MAX ) {
		const int pi = -queue.top().second;
		queue.pop();
		const gvec3 P = places[pi].pos;
		bool crowded = false;
		for ( const guess_t &g : lights ) {
			const gvec3 d = g.pos - P;
			crowded = crowded || gdot( d, d ) < GUESS_SPACING * GUESS_SPACING;
		}
		if ( crowded )
			continue;
		// at most GUESS_PER_ROOM per room: lights that see each other share a room
		int sameRoom = 0;
		for ( const guess_t &g : lights ) {
			const gvec3 d = g.pos - P;
			const float dl = sqrtf( gdot( d, d ) );
			giHit h;
			if ( dl < GUESS_ROOM && !gi_trace( scene, P, d * ( 1.0f / dl ), dl, h, false, 0.0f ) )
				sameRoom++;
		}
		if ( sameRoom >= GUESS_PER_ROOM ) {
			score[pi] = 0;
			continue;
		}
		const float s = scoreOf( P );		// (what is missing changed since it was queued)
		if ( s <= 0 )
			continue;
		if ( !queue.empty() && s < queue.top().first ) {
			queue.push( { s, -pi } );
			continue;
		}
		if ( firstScore < 0 )
			firstScore = s;
		if ( s < firstScore * GUESS_STOP )
			break;

		// every texel this place reaches, facing it, with nothing in between
		reach.clear();
		forVoxels( P, [&]( size_t v, const gvec3 & ) {
			for ( int j = voxStart[v]; j < voxStart[v + 1]; j++ )
				reach.push_back( voxTexels[j] );
		} );
		cOf.assign( reach.size(), 0.0f );
		gi_parallel_for( (int)reach.size(), [&]( int j ) {
			const giTexel &tx = bake.texels[reach[j]];
			const gvec3 o = tx.pos + tx.faceNormal * 1.0f;
			gvec3 L = P - o;
			const float d2 = gdot( L, L );
			const float w = gi_guess_window( d2 );
			if ( w <= 0 || d2 < 1.0f )
				return;
			const float d = sqrtf( d2 );
			L = L * ( 1.0f / d );
			const float cosR = gdot( tx.normal, L );
			if ( cosR <= 0 || gdot( tx.faceNormal, L ) <= 0 )
				return;
			giHit h;
			if ( d > GUESS_SOFT + DEVOGI_RAY_TMIN && gi_trace( scene, o, L, d - GUESS_SOFT, h, true, DEVOGI_RAY_TMIN ) )
				return;
			cOf[j] = cosR * w / ( d2 + GUESS_CORE * GUESS_CORE );
		} );
		double ct = 0, cc = 0;
		for ( size_t j = 0; j < reach.size(); j++ ) {
			ct += (double)cOf[j] * want[reach[j]];
			cc += (double)cOf[j] * cOf[j];
		}
		float k = cc > 0 ? (float)( ct / cc ) : 0.0f;
		// held down where it would overshoot: no more than one in ten of the texels it
		// reaches may get over twice what it wants (plus a little)
		for ( int t = 0; t < 12 && k > 0; t++ ) {
			int reached = 0, over = 0;
			for ( size_t j = 0; j < reach.size(); j++ ) {
				if ( cOf[j] <= 0 )
					continue;
				reached++;
				over += k * cOf[j] > want[reach[j]] * 1.25f + 2.0f ? 1 : 0;
			}
			if ( over * 10 <= reached )
				break;
			k *= 0.8f;
		}
		if ( k <= 0 ) {
			score[pi] = 0;
			continue;
		}
		// its size: GUESS_SOFT_BIG, or less where a wall is closer (26 directions), so no part
		// of the sphere lies behind a wall and lights the far side
		float soft = GUESS_SOFT_BIG;
		for ( int dz = -1; dz <= 1; dz++ ) {
			for ( int dy = -1; dy <= 1; dy++ ) {
				for ( int dx = -1; dx <= 1; dx++ ) {
					if ( !dx && !dy && !dz )
						continue;
					giHit h;
					if ( gi_trace( scene, P, gnorm( gvec3( (float)dx, (float)dy, (float)dz ) ), GUESS_SOFT_BIG + 2.0f, h, false, 0.0f ) )
						soft = Q_min( soft, h.t - 2.0f );
				}
			}
		}
		lights.push_back( { P, places[pi].color, k, Q_max( 2.0f, soft ) } );
		for ( size_t j = 0; j < reach.size(); j++ ) {
			const int i = reach[j];
			if ( cOf[j] <= 0 || want[i] <= 0 )
				continue;
			const float given = Q_min( want[i], k * cOf[j] );
			want[i] -= given;
			need[texVox[i]] = Q_max( 0.0f, need[texVox[i]] - given * bake.texels[i].size * bake.texels[i].size );
		}
	}
	if ( lights.empty() ) {
		dg_print( "DevoGI: light guesser: %d texels darker than the original, but no place to light them from\n", dark );
		return 0;
	}

	// 4. the guessed lights, ray traced with soft shadows onto the normal-mapped texels
	gi_parallel_for( (int)n, [&]( int i ) {
		if ( !usable[i] )
			return;
		const giTexel &tx = bake.texels[i];
		const gvec3 o = tx.pos + tx.faceNormal * 1.0f;
		uint32_t rng = gi_hash( (uint32_t)i * 2654435761u ^ 0x6E55u );
		for ( const guess_t &g : lights ) {
			gvec3 L = g.pos - o;
			const float d2 = gdot( L, L );
			if ( gi_guess_window( d2 ) <= 0 || d2 < 1.0f )
				continue;
			L = gnorm( L );
			if ( gdot( tx.faceNormal, L ) <= 0 )
				continue;
			gvec3 et, eb;
			gi_basis( L, et, eb );
			float sum = 0;
			int taken = 0, vis = 0, tested = 0;
			auto sample = [&]( float jx, float jy ) {
				taken++;
				const gvec3 target = g.pos + et * ( jx * 2.0f * g.soft ) + eb * ( jy * 2.0f * g.soft );
				gvec3 Ls = target - o;
				const float ds2 = gdot( Ls, Ls );
				if ( ds2 < 1.0f )
					return;
				const float ds = sqrtf( ds2 );
				Ls = Ls * ( 1.0f / ds );
				const float cr = gdot( tx.normal, Ls );
				if ( cr <= 0 || gdot( tx.faceNormal, Ls ) <= 0 )
					return;
				tested++;
				giHit h;
				if ( ds - 1.0f <= DEVOGI_RAY_TMIN || !gi_trace( scene, o, Ls, ds - 1.0f, h, true, DEVOGI_RAY_TMIN ) ) {
					sum += cr * gi_guess_window( ds2 ) / ( ds2 + GUESS_CORE * GUESS_CORE );
					vis++;
				}
			};
			// 4 probes, and 16 more evenly spread where they disagree (a soft shadow edge)
			for ( int s = 0; s < 4; s++ )
				sample( ( ( s & 1 ) + gi_rand( rng ) ) * 0.5f - 0.5f, ( ( s >> 1 ) + gi_rand( rng ) ) * 0.5f - 0.5f );
			if ( vis > 0 && vis < tested )
				for ( int s = 0; s < 16; s++ )
					sample( ( ( s % 4 ) + gi_rand( rng ) ) / 4.0f - 0.5f, ( ( s / 4 ) + gi_rand( rng ) ) / 4.0f - 0.5f );
			if ( sum <= 0 )
				continue;
			const float lit = g.k * sum / (float)taken;
			guessLight[i] += g.color * lit;
			guessDir[i] += L * gi_luma( g.color * lit );
		}
	}, true );

	double given = 0;
	for ( size_t i = 0; i < n; i++ )
		if ( usable[i] && origLuma[i] - ourLuma[i] >= GUESS_MIN_GAP && ourLuma[i] < origLuma[i] * GUESS_DARK )
			given += Q_min( GUESS_SHARE * ( origLuma[i] - ourLuma[i] ), gi_luma( guessLight[i] ) ) * bake.texels[i].size * bake.texels[i].size;
	dg_print( "DevoGI: light guesser: %d entity lights put back (%d texels darker than the original; %.0f%% of the wanted lift given)\n",
		(int)lights.size(), dark, missing > 0 ? 100.0 * given / missing : 0.0 );
	for ( const guess_t &g : lights )
		dg_print( "DevoGI:   guessed light at ( %.0f %.0f %.0f ), strength %.0f, colour ( %.2f %.2f %.2f )\n",
			g.pos.x, g.pos.y, g.pos.z, g.k, g.color.x, g.color.y, g.color.z );
	return (int)lights.size();
}

/*
Soft shoulder for the final colours: up to 170 everything is unchanged, above
that light rolls off smoothly towards 255 instead of clipping to flat white.
*/
static inline void gi_shoulder( float c[3] ) {
	const float knee = 170.0f, room = 255.0f - knee;
	const float m = Q_max( c[0], Q_max( c[1], c[2] ) );
	if ( m > knee ) {
		const float mm = knee + room * ( 1.0f - expf( -( m - knee ) / room ) );
		const float s = mm / m;
		c[0] *= s; c[1] *= s; c[2] *= s;
	}
}

/*
===========================================================================
Bake file (maps/<name>_HI_GI.DAT / _LO_GI.DAT in the home path)

  header:   magic "DVGI", version, BSP hash, settings hash, sizes
  then:     the new lightmap pages (rgb bytes)
  then:     new vertex colours, one rgba per BSP draw vertex (optional)

The BSP hash covers every lump, so any change to the map triggers a new
bake. The settings hash covers the version, every bake setting and the
map's light sources.
===========================================================================
*/

#pragma pack(push, 1)
struct devogiHeader_t {
	char		magic[4];		// "DVGI"
	int32_t		version;
	uint64_t	bspHash;
	uint64_t	settingsHash;
	int32_t		lightmapBytes;
	int32_t		pageSize;		// baked page width/height (128 * scale)
	int32_t		numVertexColors;// rgba entries after the lightmaps (one per draw vertex, or 0)
};
#pragma pack(pop)

static uint64_t gi_bsp_hash( const byte *fileBase, const dheader_t *header ) {
	uint64_t h = 1469598103934665603ULL;
	for ( int i = 0; i < HEADER_LUMPS; i++ ) {
		const lump_t &l = header->lumps[i];
		h = gi_fnv( h, &l.filelen, sizeof( l.filelen ) );
		if ( l.filelen > 0 )
			h = gi_fnv( h, fileBase + l.fileofs, l.filelen );
	}
	return h;
}

// Bump this when only the live bake (r_devoGI_live 1) changes: its files are baked
// again, the full bake's stay valid. 2: coloured lamps are no longer baked in.
// 3: not even their bounce light; the strong live sky only in the shade; softer masks.
// 4: the shade test blurred wide (no bright rings).
// 5: no shade test after all (it inverted the ambient occlusion); the layer 10% dimmer.
#define DEVOGI_LIVE_REVISION	5
// The same for low spec (full) bakes alone: high spec bakes stay valid when only low spec
// changes. 1: low spec is high spec minus the live lights (its bounce light, contact
// shadows and exposure, with every light source baked on top). 2: the direct light's
// direction for the normal maps (LDIR).
#define DEVOGI_LOW_REVISION	2

static uint64_t gi_settings_hash_ex( int scale, uint64_t shadersHash ) {
	char buf[512];
	Com_sprintf( buf, sizeof( buf ), "aa%g sh%g v%d ex%g r%d b%d i%g s%g ls%g lo%d sb%g e%d ao%g aod%g aor%g sat%g x%d rl%d gl%g lh%llx", g_set.aa, g_set.sheen, DEVOGI_VERSION, g_set.exposure,
		Com_Clampi( 8, 1024, g_set.rays ), Com_Clampi( 1, 16, g_set.bounces ) * 100 + Com_Clampi( 1, 32, g_set.liveBounces ),
		g_set.intensity, g_set.sky, g_set.liveSky, g_set.liveOnly ? DEVOGI_LIVE_REVISION : DEVOGI_LOW_REVISION, g_set.sunBounceBlur, g_set.entityLights,
		g_set.ao, g_set.aoDirect, g_set.aoDistance, g_set.saturation, scale,
		g_set.relight, g_set.glow, (unsigned long long)shadersHash );
	// added later, so files baked without it (boost 1) keep their hash
	if ( g_set.lampBoost != 1.0f ) {
		const size_t len = strlen( buf );
		Com_sprintf( buf + len, sizeof( buf ) - len, " lb%g", g_set.lampBoost );
	}
	if ( g_set.normalMaps > 0.0f ) {	// likewise: files baked without normal maps keep their hash
		const size_t len = strlen( buf );
		Com_sprintf( buf + len, sizeof( buf ) - len, " nm%g", g_set.normalMaps );
	}
	return gi_fnv( 1469598103934665603ULL, buf, strlen( buf ) );
}

/*
===========================================================================
Splitting the light for real-time use

The full bake above mixes everything into one lightmap: fast, but frozen.
Real-time lighting keeps the two parts apart, like modern games do:

  - direct light is drawn live by the renderer, from every lamp and the
    sun, with shadow maps. It needs the lamps themselves: neighbouring
    glowing patches of a lamp are merged into one "fixture", with the
    brightness the calibration found, so live light matches the bake.
  - bounce light is expensive and changes little, so it stays baked: in
    "bounce lightmaps" for the map's surfaces, and in a grid of light
    probes for everything that moves (players, weapons, doors).

Nothing here changes the full bake; this only saves the parts separately.
===========================================================================
*/

// float -> 16-bit half float (round to nearest; no NaNs needed here)
static uint16_t gi_float_to_half( float f ) {
	uint32_t x;
	memcpy( &x, &f, 4 );
	const uint32_t sign = ( x >> 16 ) & 0x8000u;
	int exp = (int)( ( x >> 23 ) & 0xff ) - 127 + 15;
	uint32_t mant = x & 0x7fffffu;
	if ( exp <= 0 ) {
		if ( exp < -10 )
			return (uint16_t)sign;					// too small: zero
		mant |= 0x800000u;							// a denormal half
		const int shift = 14 - exp;
		uint32_t h = mant >> shift;
		if ( ( mant >> ( shift - 1 ) ) & 1u )
			h++;
		return (uint16_t)( sign | h );
	}
	if ( exp >= 31 )
		return (uint16_t)( sign | 0x7bffu );		// too big: the largest half
	uint32_t h = sign | ( (uint32_t)exp << 10 ) | ( mant >> 13 );
	if ( mant & 0x1000u )
		h++;										// round (may carry into the exponent: fine)
	return (uint16_t)h;
}

/*
Bounce lightmaps: the bounce part of every texel (with its ambient occlusion and
exposure, exactly as the full bake mixed it in), stored at half the resolution of
the full lightmaps - bounce light is soft, so that loses nothing visible.
The alpha channel holds how much of the sun each spot sees (0..255): until the
renderer has its own sun shadows, that baked mask is the sun's shadow.
*/
// the contact shadows at the bounce maps' size (gi_build_bounce_maps), for the masks
static std::vector<uint8_t> gi_contactBounce;

static void gi_build_bounce_maps( giBake &bake, dgLiveLighting &live, bool relight, float exposure, float intensity ) {
	std::vector<float> img( bake.owner.size() * 3, 0.0f );
	for ( size_t i = 0; i < bake.texels.size(); i++ ) {
		const giTexel &tx = bake.texels[i];
		const float ao = Com_Clamp( 0.0f, 1.0f, bake.indirect[i * 4 + 3] );
		float k = intensity * gi_ao_factor( ao );
		if ( relight && tx.styleValue == 0 )
			k *= exposure;
		float *px = &img[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
		px[0] = bake.indirect[i * 4 + 0] * k;
		px[1] = bake.indirect[i * 4 + 1] * k;
		px[2] = bake.indirect[i * 4 + 2] * k;
		// live bake: the lamps' own light with its soft shadows (see lampsBaked)
		if ( i < bake.liveDirect.size() && tx.styleValue == 0 ) {
			px[0] += bake.liveDirect[i].x * exposure;
			px[1] += bake.liveDirect[i].y * exposure;
			px[2] += bake.liveDirect[i].z * exposure;
		}
		// and the contact shadows of small corners and ledges (gi_contact_ao)
		if ( i < bake.contact.size() ) {
			px[0] *= bake.contact[i];
			px[1] *= bake.contact[i];
			px[2] *= bake.contact[i];
		}
	}
	if ( getenv( "DEVOGI_DEBUG_SUNLEVELS" ) && bake.sunVis.size() == bake.texels.size() ) {
		std::vector<float> m[2];
		for ( size_t i = 0; i < bake.texels.size(); i++ ) {
			const giTexel &tx = bake.texels[i];
			const float *px = &img[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
			m[bake.sunVis[i] >= 0.5f ? 1 : 0].push_back( Q_max( px[0], Q_max( px[1], px[2] ) ) );
		}
		for ( int k = 0; k < 2; k++ ) {
			std::sort( m[k].begin(), m[k].end() );
			auto pc = [&]( float q ) { return m[k].empty() ? 0.0f : m[k][(size_t)( q * ( m[k].size() - 1 ) )]; };
			dg_print( "DevoGI debug bounce map (%s) %s %d texels: max channel p50 %.0f p90 %.0f p99 %.0f max %.0f\n",
				relight ? "relit" : "plain", k ? "sunlit" : "shade", (int)m[k].size(), pc( 0.5f ), pc( 0.9f ), pc( 0.99f ), pc( 1.0f ) );
		}
	}
	live.lampsBaked = relight && !bake.liveDirect.empty();
	std::vector<char> filled;
	gi_dilate( bake, img, &filled );

	// the sun's visibility goes into the alpha channel, grown into empty pixels the same way
	std::vector<float> vis( bake.owner.size() * 3, 0.0f );
	if ( !bake.sunVis.empty() ) {
		for ( size_t i = 0; i < bake.texels.size(); i++ ) {
			const giTexel &tx = bake.texels[i];
			vis[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3] = bake.sunVis[i];
		}
		gi_dilate( bake, vis );
	}

	// the contact shadows (gi_contact_ao), grown into empty pixels the same way: they go
	// into the lamp masks' last channel, so the shader puts them on the live light too
	std::vector<float> cont;
	if ( !bake.contact.empty() ) {
		cont.assign( bake.owner.size() * 3, 1.0f );
		for ( size_t i = 0; i < bake.texels.size() && i < bake.contact.size(); i++ ) {
			const giTexel &tx = bake.texels[i];
			cont[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3] = bake.contact[i];
		}
		gi_dilate( bake, cont );
	}

	// average each 2x2 block, counting only pixels that hold light (empty space would
	// darken the edges of every polygon). Where the block holds any real texel, only real
	// texels count, never padding: padding between two islands packed close together may
	// carry the other island's light, and averaged in it gave thin bright lines along
	// the edges of narrow strips (wall feet, trims). Padding is used only for blocks that
	// have no texel at all.
	const int f = DEVOGI_LM_SIZE > DEVOGI_BSP_LM_SIZE ? 2 : 1;
	const int bs = DEVOGI_LM_SIZE / f;
	live.bouncePageSize = bs;
	live.bounce.assign( (size_t)bake.numPages * bs * bs * 4, 0 );
	gi_contactBounce.clear();
	if ( !cont.empty() )
		gi_contactBounce.assign( (size_t)bake.numPages * bs * bs, 255 );
	for ( int p = 0; p < bake.numPages; p++ ) {
		for ( int y = 0; y < bs; y++ ) {
			for ( int x = 0; x < bs; x++ ) {
				float sum[4] = { 0, 0, 0, 0 }, contactSum = 0;
				int n = 0;
				bool real = false;
				for ( int dy = 0; dy < f; dy++ )
					for ( int dx = 0; dx < f; dx++ )
						real = real || bake.owner[( (size_t)p * DEVOGI_LM_SIZE + y * f + dy ) * DEVOGI_LM_SIZE + x * f + dx] >= 0;
				for ( int dy = 0; dy < f; dy++ ) {
					for ( int dx = 0; dx < f; dx++ ) {
						const size_t q = ( (size_t)p * DEVOGI_LM_SIZE + y * f + dy ) * DEVOGI_LM_SIZE + x * f + dx;
						if ( !filled[q] || ( real && bake.owner[q] < 0 ) )
							continue;
						sum[0] += img[q * 3]; sum[1] += img[q * 3 + 1]; sum[2] += img[q * 3 + 2];
						sum[3] += vis[q * 3];
						if ( !cont.empty() )
							contactSum += cont[q * 3];
						n++;
					}
				}
				if ( !n )
					continue;
				uint8_t *o = &live.bounce[( ( (size_t)p * bs + y ) * bs + x ) * 4];
				float c[3] = { sum[0] / n, sum[1] / n, sum[2] / n };
				gi_shoulder( c );	// lamp light right by a lamp rolls off instead of clipping
				for ( int k = 0; k < 3; k++ )
					o[k] = (uint8_t)Com_Clampi( 0, 255, (int)( c[k] + 0.5f ) );
				o[3] = (uint8_t)Com_Clampi( 0, 255, (int)( sum[3] / n * 255.0f + 0.5f ) );
				if ( !gi_contactBounce.empty() )
					gi_contactBounce[( (size_t)p * bs + y ) * bs + x] = (uint8_t)Com_Clampi( 0, 255, (int)( contactSum / n * 255.0f + 0.5f ) );
			}
		}
	}
}

/*
Light probes: a 3D grid over the whole map, 64 units apart (wider on huge maps).
Each probe looks in 6 directions and stores the bounce light coming from each -
an "ambient cube". A player model reads the 8 probes around it and lights every
part of itself from the matching directions, so a red wall on its left tints its
left side. Probes inside walls or outside the map are marked invalid and get the
average of their valid neighbours, so a renderer can sample anywhere.
*/
static void gi_build_probes( giBake &bake, dgLiveLighting &live, float intensity, int rays,
	const giLightGrid *lightGrid, const std::vector<float> &groupScale, float exposure ) {
	const giScene &scene = bake.scene;
	if ( scene.verts.empty() )
		return;
	gvec3 mins( DEVOGI_INF, DEVOGI_INF, DEVOGI_INF ), maxs( -DEVOGI_INF, -DEVOGI_INF, -DEVOGI_INF );
	for ( const giVert &v : scene.verts ) {
		mins = gmin( mins, v.xyz );
		maxs = gmax( maxs, v.xyz );
	}

	// 64 units apart, wider if the map is so big that the grid would get huge
	float spacing = 64.0f;
	int dims[3];
	while ( 1 ) {
		for ( int k = 0; k < 3; k++ ) {
			const float lo = k == 0 ? mins.x : ( k == 1 ? mins.y : mins.z );
			const float hi = k == 0 ? maxs.x : ( k == 1 ? maxs.y : maxs.z );
			dims[k] = Q_max( 1, (int)ceilf( ( hi - lo ) / spacing ) + 1 );
		}
		if ( (size_t)dims[0] * dims[1] * dims[2] <= 400000 || spacing > 1024 )
			break;
		spacing *= 1.25f;
	}
	const size_t count = (size_t)dims[0] * dims[1] * dims[2];
	live.probeSpacing = spacing;
	live.probeOrigin[0] = mins.x; live.probeOrigin[1] = mins.y; live.probeOrigin[2] = mins.z;
	for ( int k = 0; k < 3; k++ )
		live.probeDims[k] = dims[k];

	std::vector<float> cube( count * 18, 0.0f );
	std::vector<uint8_t> valid( count, 0 );
	std::vector<uint8_t> sunVis( count, 0 );
	const gvec3 axes[6] = { gvec3( 1, 0, 0 ), gvec3( -1, 0, 0 ), gvec3( 0, 1, 0 ), gvec3( 0, -1, 0 ), gvec3( 0, 0, 1 ), gvec3( 0, 0, -1 ) };
	const int probeRays = Q_max( 32, rays / 2 );	// a probe has no neighbours to blend with

	gi_progress_stage( "Light probes for models", 0.96f, 0.035f );
	gi_parallel_for( (int)count, [&]( int i ) {
		const int x = (int)( i % dims[0] ), y = (int)( ( i / dims[0] ) % dims[1] ), z = (int)( i / ( (size_t)dims[0] * dims[1] ) );
		const gvec3 pos( mins.x + x * spacing, mins.y + y * spacing, mins.z + z * spacing );

		// inside a wall or outside the sealed map, rays mostly hit the backs of faces
		int bad = 0, tested = 0;
		for ( int k = 0; k < 14; k++ ) {
			gvec3 d = k < 6 ? axes[k] : gnorm( gvec3( ( k & 1 ) ? 1.0f : -1.0f, ( k & 2 ) ? 1.0f : -1.0f, ( k & 4 ) ? 1.0f : -1.0f ) );
			giHit hit;
			tested++;
			if ( !gi_trace( scene, pos, d, 16384.0f, hit, false ) ) {
				bad++;	// escaped: we are outside the map
				continue;
			}
			const giTri &t = scene.tris[hit.tri];
			if ( !scene.surfs[t.surf].sky && gdot( t.n, d ) > 0 )
				bad++;
		}
		if ( bad * 10 > tested * 3 )
			return;
		valid[i] = 1;
		if ( gi_hasSun ) {
			// how much of the sun is visible from here: 16 rays spread over the sun's disc
			gvec3 st, sb;
			gi_basis( gi_sunDir, st, sb );
			int seen = 0;
			for ( int k = 0; k < 16; k++ ) {
				const float jx = ( ( k & 3 ) + 0.5f ) / 4.0f - 0.5f, jy = ( ( k >> 2 ) + 0.5f ) / 4.0f - 0.5f;
				float dx, dy;
				gi_sun_disc( jx, jy, dx, dy );
				const gvec3 d = gnorm( gi_sunDir + st * dx + sb * dy );
				giHit hit;
				if ( !gi_trace( scene, pos, d, 16384.0f, hit, false ) || scene.surfs[scene.tris[hit.tri].surf].sky )
					seen++;
			}
			sunVis[i] = (uint8_t)( seen * 255 / 16 );
		}
	}, true );

	// the bounce light from 6 directions of every probe in open space, all at once
	{
		std::vector<float> g( count * 6 * 4, 0.0f );
		std::vector<giGatherJob> jobs;
		for ( size_t i = 0; i < count; i++ ) {
			if ( !valid[i] )
				continue;
			const int x = (int)( i % dims[0] ), y = (int)( ( i / dims[0] ) % dims[1] ), z = (int)( i / ( (size_t)dims[0] * dims[1] ) );
			const gvec3 pos( mins.x + x * spacing, mins.y + y * spacing, mins.z + z * spacing );
			for ( int a = 0; a < 6; a++ )
				jobs.push_back( { pos, axes[a], axes[a], 0, (uint32_t)i * 2654435761u + (uint32_t)a * 97u, probeRays, false, &g[( i * 6 + a ) * 4] } );
		}
		gi_gather_many( bake, jobs, false );
		for ( size_t i = 0; i < count; i++ )
			for ( int a = 0; a < 6; a++ )
				for ( int k = 0; k < 3; k++ )
					cube[i * 18 + a * 3 + k] = g[( i * 6 + a ) * 4 + k] * intensity;
	}

	// invalid probes take the average of their valid (or already filled) neighbours
	std::vector<uint8_t> have = valid;
	for ( int pass = 0; pass < 8; pass++ ) {
		std::vector<uint8_t> next = have;
		bool changed = false;
		for ( size_t i = 0; i < count; i++ ) {
			if ( have[i] )
				continue;
			const int x = (int)( i % dims[0] ), y = (int)( ( i / dims[0] ) % dims[1] ), z = (int)( i / ( (size_t)dims[0] * dims[1] ) );
			float sum[18] = {};
			int sunSum = 0;
			int n = 0;
			const int nb[6][3] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
			for ( const auto &o : nb ) {
				const int xx = x + o[0], yy = y + o[1], zz = z + o[2];
				if ( xx < 0 || yy < 0 || zz < 0 || xx >= dims[0] || yy >= dims[1] || zz >= dims[2] )
					continue;
				const size_t j = ( (size_t)zz * dims[1] + yy ) * dims[0] + xx;
				if ( !have[j] )
					continue;
				for ( int k = 0; k < 18; k++ )
					sum[k] += cube[j * 18 + k];
				sunSum += sunVis[j];
				n++;
			}
			if ( n ) {
				for ( int k = 0; k < 18; k++ )
					cube[i * 18 + k] = sum[k] / n;
				sunVis[i] = (uint8_t)( sunSum / n );
				next[i] = 1;
				changed = true;
			}
		}
		have.swap( next );
		if ( !changed )
			break;
	}

	live.probes.resize( count * 18 );
	for ( size_t k = 0; k < count * 18; k++ )
		live.probes[k] = gi_float_to_half( cube[k] );
	live.probeValid.swap( valid );
	live.probeSun.swap( sunVis );

	/*
	The direct light too (lamps and the sun, with their shadows), from the same 6
	directions: with it, the probes hold all the light at that spot, and models
	(players, weapons, items) can be lit exactly like the walls around them - instead
	of by the map's old light grid from q3map2.
	*/
	live.probesDirect.assign( count * 18, 0 );
	if ( lightGrid ) {
		std::vector<float> direct( count * 18, 0.0f );
		gi_parallel_for( (int)count, [&]( int i ) {
			if ( !live.probeValid[i] )
				return;
			const int x = (int)( i % dims[0] ), y = (int)( ( i / dims[0] ) % dims[1] ), z = (int)( i / ( (size_t)dims[0] * dims[1] ) );
			const gvec3 pos( mins.x + x * spacing, mins.y + y * spacing, mins.z + z * spacing );
			for ( int a = 0; a < 6; a++ ) {
				gvec3 total;
				gi_direct_point( bake, *lightGrid, pos, axes[a], axes[a], (uint32_t)i * 40503u + (uint32_t)a * 131u, 0.0f,
					[&]( int group, const gvec3 &rgb ) {
						total += rgb * ( group < (int)groupScale.size() ? groupScale[group] : 1.0f );
					} );
				direct[(size_t)i * 18 + a * 3 + 0] = total.x * exposure;
				direct[(size_t)i * 18 + a * 3 + 1] = total.y * exposure;
				direct[(size_t)i * 18 + a * 3 + 2] = total.z * exposure;
			}
		} );
		for ( size_t k = 0; k < count * 18; k++ )
			live.probesDirect[k] = gi_float_to_half( direct[k] );
	}

	size_t numValid = 0;
	for ( uint8_t v : live.probeValid )
		numValid += v;
	dg_print( "DevoGI: %d x %d x %d light probes, %d units apart, %d in open space\n",
		dims[0], dims[1], dims[2], (int)spacing, (int)numValid );
}

/*
Fixtures: the lamps for real-time light. The bake cuts every glowing surface into
small patches (that's what makes its shadows soft); a renderer wants one light per
lamp instead. Patches of the same shader that face the same way and touch are one
lamp: they are merged, keeping their total strength, centre and size.
*/
// the calibration group of each fixture (gi_build_fixtures), -1 for light entities (they
// share their group with every other light entity)
static std::vector<int> gi_fixtureGroup;

static void gi_build_fixtures( dgLiveLighting &live, float exposure, const std::vector<float> &groupScale ) {
	auto scaleOf = [&]( int group ) {
		return group >= 0 && group < (int)groupScale.size() ? groupScale[group] : 1.0f;
	};
	const int n = (int)gi_lights.size();

	// union-find over the patches
	std::vector<int> parent( n );
	for ( int i = 0; i < n; i++ )
		parent[i] = i;
	std::function<int( int )> root = [&]( int i ) { return parent[i] == i ? i : ( parent[i] = root( parent[i] ) ); };
	for ( int i = 0; i < n; i++ ) {
		const devoLight_t &a = gi_lights[i];
		if ( a.shader < 0 )
			continue;	// light entities stay single lights
		for ( int j = i + 1; j < n; j++ ) {
			const devoLight_t &b = gi_lights[j];
			if ( b.shader != a.shader || gdot( a.normal, b.normal ) < 0.9f )
				continue;
			const gvec3 d = a.origin - b.origin;
			const float link = gi_lamp_link( a, b );
			if ( gdot( d, d ) > link * link )
				continue;
			parent[root( i )] = root( j );
		}
	}

	std::vector<std::vector<int>> members( n );
	for ( int i = 0; i < n; i++ )
		members[root( i )].push_back( i );

	live.fixtures.clear();
	gi_fixtureGroup.clear();
	for ( int r = 0; r < n; r++ ) {
		const std::vector<int> &m = members[r];
		if ( m.empty() )
			continue;
		const devoLight_t &first = gi_lights[m[0]];
		const float strength = scaleOf( first.group ) * exposure;
		float photons = 0;
		gvec3 centre, normal, colour;
		for ( int i : m ) {
			const devoLight_t &lt = gi_lights[i];
			photons += lt.photons;
			colour += lt.color * lt.photons;
			centre += lt.origin * lt.photons;
			normal += lt.normal * lt.photons;
		}
		if ( photons <= 0 || strength <= 0 )
			continue;	// a lamp the calibration switched off
		centre = centre * ( 1.0f / photons );

		dgFixture fx = {};
		fx.maskChannel = -1;
		fx.origin[0] = centre.x; fx.origin[1] = centre.y; fx.origin[2] = centre.z;
		fx.shader = first.shader;
		if ( first.shader < 0 && first.clearance > 0 )
			fx.shader = -2;		// a glowing effect (see DG_ExtractLights): its masks skip its own torch too
		// (one glow mask can have spots of several colours: the lamp gets their mix)
		const gvec3 rgb = first.masked ? colour * strength : first.color * ( photons * strength );
		fx.rgb[0] = rgb.x; fx.rgb[1] = rgb.y; fx.rgb[2] = rgb.z;

		float reach = 0;
		if ( first.size > 0 ) {
			// a glowing rectangle: its extent along two edges, around the centre
			const gvec3 nn = gnorm( normal );
			gvec3 u, v;
			gi_basis( nn, u, v );
			// the spots of a glow mask know their own shape: a thin line stays thin
			const bool shaped = first.masked && first.halfU > 0;
			if ( shaped ) {
				u = gnorm( first.axisU - nn * gdot( first.axisU, nn ) );
				v = gnorm( gcross( nn, u ) );
			}
			float hu = 0, hv = 0;
			for ( int i : m ) {
				const devoLight_t &lt = gi_lights[i];
				const gvec3 d = lt.origin - centre;
				float ru = lt.size * 0.5f, rv = ru;
				if ( shaped && lt.halfU > 0 ) {
					ru = fabsf( gdot( lt.axisU, u ) ) * lt.halfU + fabsf( gdot( lt.axisV, u ) ) * lt.halfV;
					rv = fabsf( gdot( lt.axisU, v ) ) * lt.halfU + fabsf( gdot( lt.axisV, v ) ) * lt.halfV;
				}
				hu = Q_max( hu, fabsf( gdot( d, u ) ) + ru );
				hv = Q_max( hv, fabsf( gdot( d, v ) ) + rv );
				reach = Q_max( reach, sqrtf( gdot( d, d ) ) + lt.radius );
			}
			fx.normal[0] = nn.x; fx.normal[1] = nn.y; fx.normal[2] = nn.z;
			fx.axisU[0] = u.x; fx.axisU[1] = u.y; fx.axisU[2] = u.z;
			fx.halfU = hu;
			fx.halfV = hv;
		} else {
			reach = first.radius;	// a light entity: shines everywhere from one point
		}
		fx.reach = reach;
		live.fixtures.push_back( fx );
		gi_fixtureGroup.push_back( first.shader >= 0 ? first.group : -1 );
	}

	live.hasSun = gi_hasSun;
	if ( gi_hasSun ) {
		const gvec3 rgb = gi_sunColor * ( gi_sunIntensity * scaleOf( gi_sunGroup ) * exposure );
		live.sunDir[0] = gi_sunDir.x; live.sunDir[1] = gi_sunDir.y; live.sunDir[2] = gi_sunDir.z;
		live.sunRgb[0] = rgb.x; live.sunRgb[1] = rgb.y; live.sunRgb[2] = rgb.z;
	}
	dg_print( "DevoGI: %d light patches merged into %d lamps for real-time light%s\n",
		n, (int)live.fixtures.size(), gi_hasSun ? ", plus the sun" : "" );
}

/*
Lamp shadow masks (live bake, see dgLiveLighting::lampsBaked). For every pixel of
the live layer: which lamps light it most (up to four), and how much of each it
sees - traced from the pixel to points spread over the lamp's glowing rectangle,
so the masks are as soft as the baked shadows. Every lamp gets one of up to 15
channels (four RGBA layers, as many as the map needs); two lamps that light the same
pixels share one only when there are no more channels (see step 2).
*/
static void gi_build_lamp_masks( const giBake &bake, dgLiveLighting &live ) {
	const int bs = live.bouncePageSize;
	const int nf = (int)live.fixtures.size();
	// (low spec bakes them too: there the masks tell which spots a character can
	// shadow from each light source, see the renderer's low spec shadows)
	if ( bs <= 0 || nf <= 0 || !live.relit )
		return;
	const int f = Q_max( 1, DEVOGI_LM_SIZE / bs );
	const size_t npix = (size_t)bake.numPages * bs * bs;

	// one texel stands for each mask pixel
	std::vector<int> rep( npix, -1 );
	gi_parallel_for( bake.numPages * bs, [&]( int row ) {
		const int p = row / bs, y = row % bs;
		for ( int x = 0; x < bs; x++ ) {
			for ( int dy = 0; dy < f && rep[(size_t)row * bs + x] < 0; dy++ ) {
				for ( int dx = 0; dx < f; dx++ ) {
					const int o = bake.owner[( (size_t)p * DEVOGI_LM_SIZE + y * f + dy ) * DEVOGI_LM_SIZE + x * f + dx];
					if ( o >= 0 && !bake.texels[o].buried && bake.texels[o].styleValue == 0 ) {
						rep[(size_t)row * bs + x] = o;
						break;
					}
				}
			}
		}
	} );

	struct lamp_t { gvec3 c, n, u, v; float hu, hv, power, reach; bool rect; };
	std::vector<lamp_t> lamps( nf );
	for ( int i = 0; i < nf; i++ ) {
		const dgFixture &fx = live.fixtures[i];
		lamp_t &l = lamps[i];
		l.c = gvec3( fx.origin[0], fx.origin[1], fx.origin[2] );
		l.n = gvec3( fx.normal[0], fx.normal[1], fx.normal[2] );
		l.rect = gdot( l.n, l.n ) > 0.5f;
		l.u = gvec3( fx.axisU[0], fx.axisU[1], fx.axisU[2] );
		l.v = l.rect ? gnorm( gcross( l.n, l.u ) ) : gvec3();
		l.hu = fx.halfU; l.hv = fx.halfV;
		l.power = Q_max( fx.rgb[0], Q_max( fx.rgb[1], fx.rgb[2] ) );
		l.reach = fx.reach;
	}

	// 1. the eight lamps that light each pixel most, and how much (with only four, a
	// corridor lit evenly from both sides kept the lamps of one side and lost the
	// other side's highlights)
	static constexpr int TOP = 8;
	std::vector<int16_t> top( npix * TOP, -1 );
	std::vector<float> topE( npix * TOP, 0.0f );
	// and the ninth strongest: the eight's masks fade out as one of them comes down to it
	// (see step 3)
	std::vector<float> fifthE( npix, 0.0f );
	gi_parallel_for( (int)( npix / 4096 + 1 ), [&]( int chunk ) {
		const size_t a = (size_t)chunk * 4096, b = Q_min( npix, a + 4096 );
		for ( size_t q = a; q < b; q++ ) {
			if ( rep[q] < 0 )
				continue;
			const giTexel &tx = bake.texels[rep[q]];
			const gvec3 o = tx.pos + tx.faceNormal * 1.0f;
			float best[TOP + 1] = {};
			int16_t *t = &top[q * TOP];
			for ( int i = 0; i < nf; i++ ) {
				const lamp_t &l = lamps[i];
				gvec3 L = l.c - o;
				const float d2 = gdot( L, L );
				if ( d2 > l.reach * l.reach || d2 < 1e-4f )
					continue;
				L = L * ( 1.0f / sqrtf( d2 ) );
				const float cr = gdot( tx.normal, L );
				const float ce = l.rect ? -gdot( l.n, L ) : 1.0f;
				if ( cr <= 0 || ce <= 0 )
					continue;
				const float e = l.power * cr * ce / Q_max( d2, 16.0f );
				if ( e < 0.5f )
					continue;	// too faint here to matter
				if ( e <= best[TOP] )
					continue;
				int k = TOP;
				while ( k > 0 && e > best[k - 1] )
					k--;
				for ( int m = TOP; m > k; m-- ) {
					best[m] = best[m - 1];
					if ( m < TOP )
						t[m] = t[m - 1];
				}
				best[k] = e;
				if ( k < TOP )
					t[k] = (int16_t)i;
			}
			for ( int k = 0; k < TOP; k++ )
				topE[q * TOP + k] = best[k];
			fifthE[q] = best[TOP];
		}
	} );

	/*
	2. channels: two lamps that both light a pixel must differ - when the weaker one
	gives at least 15% of the stronger one's light there; a fainter overlap may share a
	channel, and the stronger lamp keeps that pixel (step 3). The channels are handed
	out "most constrained first" (DSATUR graph colouring): next is always the lamp
	whose neighbours already use the most channels, the most powerful on a tie. Rows of
	strip lights get channels this way where strongest-first ran out.
	*/
	const float shareFrac = 0.15f;
	std::vector<char> shares( (size_t)nf * nf, 0 );
	// and how much light the weaker of two lamps would lose to the other in all the pixels
	// they share, should they end up on one channel (see below)
	std::vector<float> overlap( (size_t)nf * nf, 0.0f );
	for ( size_t q = 0; q < npix; q++ ) {
		const int16_t *t = &top[q * TOP];
		const float *e = &topE[q * TOP];
		for ( int a = 0; a < TOP && t[a] >= 0; a++ )
			for ( int b = a + 1; b < TOP && t[b] >= 0; b++ ) {
				const float lost = Q_min( e[a], e[b] );
				overlap[(size_t)t[a] * nf + t[b]] += lost;
				overlap[(size_t)t[b] * nf + t[a]] += lost;
				if ( e[b] < e[a] * shareFrac )
					continue;	// a faint overlap: they may share
				shares[(size_t)t[a] * nf + t[b]] = 1;
				shares[(size_t)t[b] * nf + t[a]] = 1;
			}
	}
	// (channel 3 - the first layer's alpha - is not a lamp's: it holds the contact shadows, see gi_build_live)
	/*
	Every lamp gets a channel - up to 15 of them (4 layers), as many as the map needs - so
	every lamp's live light keeps out of the places its light doesn't reach. With only 7
	channels about half the lamps of a big map had none, and those were drawn live only
	while they threw the shadows of what moves: with nothing to stop them at walls, their
	highlights faded in and out across rooms as the player walked. A lamp that finds all
	channels taken by lamps it overlaps shares the one where it loses the least light
	(where two lamps on one channel meet, the stronger keeps the pixel, see step 3): the
	weaker lamp's live part is then missing there, but never shines through a wall.
	*/
	const int channels = dgLiveLighting::maskLayersMax * 4;
	for ( int i = 0; i < nf; i++ )
		live.fixtures[i].maskChannel = -1;
	std::vector<char> done( nf, 0 );
	// coloured lamps choose first: their highlights and the shadows of what moves are the
	// most visible live light, and their mask keeps that light from shining through walls
	std::vector<char> colored( nf, 0 );
	for ( int i = 0; i < nf; i++ )
		colored[i] = DG_FixtureColored( live.fixtures[i] ) ? 1 : 0;
	int shared = 0;
	for ( int step = 0; step < nf; step++ ) {
		// the uncoloured lamp whose neighbours use the most different channels
		int pick = -1, pickSat = -1;
		for ( int i = 0; i < nf; i++ ) {
			if ( done[i] )
				continue;
			bool used[dgLiveLighting::maskLayersMax * 4] = {};
			int sat = 0;
			for ( int j = 0; j < nf; j++ ) {
				const int c = live.fixtures[j].maskChannel;
				if ( c >= 0 && shares[(size_t)i * nf + j] && !used[c] ) {
					used[c] = true;
					sat++;
				}
			}
			if ( pick >= 0 && colored[pick] != colored[i] ) {
				if ( colored[i] ) {
					pick = i;
					pickSat = sat;
				}
				continue;
			}
			if ( sat > pickSat || ( sat == pickSat && lamps[i].power > lamps[pick].power ) ) {
				pick = i;
				pickSat = sat;
			}
		}
		done[pick] = 1;
		bool used[dgLiveLighting::maskLayersMax * 4] = {};
		for ( int j = 0; j < nf; j++ )
			if ( shares[(size_t)pick * nf + j] && live.fixtures[j].maskChannel >= 0 )
				used[live.fixtures[j].maskChannel] = true;
		for ( int c = 0; c < channels; c++ ) {
			if ( c == 3 )
				continue;	// the contact shadows
			if ( !used[c] ) {
				live.fixtures[pick].maskChannel = c;
				break;
			}
		}
		if ( live.fixtures[pick].maskChannel < 0 ) {
			// all taken: the channel where it loses the least light to the lamps already on it
			float lost[dgLiveLighting::maskLayersMax * 4] = {};
			for ( int j = 0; j < nf; j++ ) {
				const int c = live.fixtures[j].maskChannel;
				if ( c >= 0 )
					lost[c] += overlap[(size_t)pick * nf + j];
			}
			int best = -1;
			for ( int c = 0; c < channels; c++ )
				if ( c != 3 && ( best < 0 || lost[c] < lost[best] ) )
					best = c;
			live.fixtures[pick].maskChannel = best;
			shared++;
		}
	}

	// as many layers as the channels handed out need (the renderer reads only those)
	int highest = 3;
	for ( int i = 0; i < nf; i++ )
		highest = Q_max( highest, live.fixtures[i].maskChannel );
	const int layers = Com_Clampi( dgLiveLighting::maskLayersMin, dgLiveLighting::maskLayersMax, highest / 4 + 1 );

	// 3. how much of each lamp a pixel sees: rays to points spread over the lamp
	live.lampMask.assign( npix * 4 * layers, 0 );
	// 4 x 4 points over the rectangle (one for a point light), each traced from a different
	// texel of the mask pixel's block: soft, anti-aliased mask edges even right by a lamp
	const int S = 16;
	const size_t chunkPix = 65536;
	std::vector<dgGpuRay> rays;
	std::vector<dgGpuHit> hits;
	std::vector<char> behind;					// per ray: the lamp point is behind the face
	std::vector<std::pair<size_t, int>> owner;	// ray group -> (mask pixel, channel)
	std::vector<float> ownerFade;				// ray group -> how much of its mask it keeps
	for ( size_t a = 0; a < npix; a += chunkPix ) {
		const size_t b = Q_min( npix, a + chunkPix );
		rays.clear();
		behind.clear();
		owner.clear();
		ownerFade.clear();
		for ( size_t q = a; q < b; q++ ) {
			if ( rep[q] < 0 )
				continue;
			// the texels of this mask pixel's block (one when it has only one)
			gvec3 origins[4], originN[4];
			int numOrigins = 0;
			{
				const size_t page = q / ( (size_t)bs * bs ), rest = q % ( (size_t)bs * bs );
				const int y = (int)( rest / bs ), x = (int)( rest % bs );
				for ( int dy = 0; dy < f && numOrigins < 4; dy++ ) {
					for ( int dx = 0; dx < f && numOrigins < 4; dx++ ) {
						const int o = bake.owner[( page * DEVOGI_LM_SIZE + y * f + dy ) * DEVOGI_LM_SIZE + x * f + dx];
						if ( o >= 0 && !bake.texels[o].buried && bake.texels[o].styleValue == 0
							&& bake.texels[o].surf == bake.texels[rep[q]].surf ) {
							originN[numOrigins] = bake.texels[o].faceNormal;
							origins[numOrigins++] = bake.texels[o].pos + bake.texels[o].faceNormal * 1.0f;
						}
					}
				}
				if ( !numOrigins ) {
					originN[numOrigins] = bake.texels[rep[q]].faceNormal;
					origins[numOrigins++] = bake.texels[rep[q]].pos + bake.texels[rep[q]].faceNormal * 1.0f;
				}
			}
			bool written[dgLiveLighting::maskLayersMax * 4] = {};
			for ( int k = 0; k < TOP; k++ ) {
				const int li = top[q * TOP + k];
				if ( li < 0 || live.fixtures[li].maskChannel < 0 )
					continue;
				// two lamps on one channel here (a faint overlap): the stronger one, first
				// in 'top', keeps the pixel
				if ( written[live.fixtures[li].maskChannel] )
					continue;
				written[live.fixtures[li].maskChannel] = true;
				const lamp_t &l = lamps[li];
				owner.push_back( std::make_pair( q, live.fixtures[li].maskChannel ) );
				/*
				A soft handover: a light source counts here only while it is one of the four
				strongest, and where a fifth overtook it its mask fell from its full value to
				nothing at once - its highlight ended in a hard line (round seams on shiny
				floors, where equal strengths lie on curves). Its mask now fades out as it
				comes down to the fifth strongest's light - fully kept from a third above it -
				so at the crossing both are at nothing and the handover is smooth.
				*/
				{
					const float ek = topE[q * TOP + k], e5 = fifthE[q];
					const float x = ek > 0.0f ? Com_Clamp( 0.0f, 1.0f, ( ek - e5 ) / ( ek * 0.25f ) ) : 0.0f;
					ownerFade.push_back( e5 > 0.0f ? x * x * ( 3.0f - 2.0f * x ) : 1.0f );
				}
				for ( int s = 0; s < S; s++ ) {
					const gvec3 &o = origins[( s + ( s / 4 ) ) % numOrigins];
					const gvec3 &on = originN[( s + ( s / 4 ) ) % numOrigins];
					// points spread over the lamp's own rectangle (a point lamp: the point), as in
					// the beta 0.0.1 release
					const float gx = ( ( s % 4 ) + 0.5f ) / 4.0f * 2.0f - 1.0f;
					const float gy = ( ( s / 4 ) + 0.5f ) / 4.0f * 2.0f - 1.0f;
					gvec3 target = l.c;
					if ( l.rect )
						target += l.u * ( gx * l.hu * 0.9f ) + l.v * ( gy * l.hv * 0.9f );
					gvec3 d = target - o;
					const float len = sqrtf( gdot( d, d ) );
					dgGpuRay r;
					r.origin[0] = o.x; r.origin[1] = o.y; r.origin[2] = o.z;
					r.tmin = DEVOGI_RAY_TMIN;
					d = d * ( 1.0f / Q_max( len, 1e-3f ) );
					r.dir[0] = d.x; r.dir[1] = d.y; r.dir[2] = d.z;
					// (a flare - a light with a shader but no surface - glows inside something:
					// its rays stop short of it, as in the bake, see devoLight_t::clearance)
					const float clear = ( !l.rect && ( live.fixtures[li].shader >= 0 || live.fixtures[li].shader == -2 ) ) ? DEVOGI_FLARE_CLEARANCE : 0.5f;
					r.tmax = Q_max( DEVOGI_RAY_TMIN + 0.01f, len - clear );
					rays.push_back( r );
					/*
					A lamp behind the face's own plane is not seen, as in the bake's own lamp
					light (gi_direct_point: only lamps the surface faces give light). Without
					this, a ray to it left the surface backwards through the first
					DEVOGI_RAY_TMIN units, which rays ignore - at a corner or on a thin face it
					came out on the other side of the wall and found the lamp there: the mask
					let that lamp's live light through and a bright line lit the corner.
					*/
					behind.push_back( gdot( on, target - o ) <= 0.0f ? 1 : 0 );
				}
			}
		}
		if ( rays.empty() )
			continue;
		hits.resize( rays.size() );
		gi_trace_many( bake, rays.data(), hits.data(), rays.size(), true );
		for ( size_t g = 0; g < owner.size(); g++ ) {
			int seen = 0;
			for ( int s = 0; s < S; s++ )
				if ( hits[g * S + s].tri < 0 && !behind[g * S + s] )
					seen++;
			const int ch = owner[g].second;		// layer ch / 4, component ch % 4
			live.lampMask[( (size_t)( ch / 4 ) * npix + owner[g].first ) * 4 + ch % 4] = (uint8_t)( seen * 255 * ownerFade[g] / S + 0.5f );
		}
	}

	dg_print( "DevoGI: lamp shadow masks: %d lamps on %d channels in %d layers (%d of them share a channel with lamps they overlap)\n",
		nf, highest, layers, shared );
}

/*
Coloured lamps left without a mask channel (more of them overlap than there are
channels). High spec draws a coloured lamp live in full, inside its mask - without
one there was nothing to stop its light at walls, and a red lamp lit the far side of
a wall. Those few go back into the bake: their light and soft shadows join the lamps'
baked light, and the renderer treats them like every other baked lamp (maskChannel
-2: baked, not live). Their highlights and the shadows of moving things are lost,
their walls hold again.
*/
static void gi_bake_unmasked_colored( giBake &bake, dgLiveLighting &live, const giLightGrid *lightGrid, float exposure, float intensity,
	const std::vector<float> &groupScale ) {
	if ( !lightGrid || bake.liveDirect.size() != bake.texels.size() || gi_fixtureGroup.size() != live.fixtures.size() )
		return;
	std::vector<char> bakeGroup( groupScale.size(), 0 );
	std::vector<std::pair<gvec3, float>> reach;
	for ( size_t f = 0; f < live.fixtures.size(); f++ ) {
		dgFixture &fx = live.fixtures[f];
		const int g = gi_fixtureGroup[f];
		if ( fx.maskChannel >= 0 || !DG_FixtureColored( fx ) || g < 0 || g >= (int)bakeGroup.size() )
			continue;
		bakeGroup[g] = 1;
		fx.maskChannel = -2;
		reach.push_back( std::make_pair( gvec3( fx.origin[0], fx.origin[1], fx.origin[2] ), fx.reach ) );
	}
	if ( reach.empty() )
		return;
	const int n = (int)bake.texels.size();
	gi_parallel_for( n, [&]( int i ) {
		const giTexel &tx = bake.texels[i];
		if ( tx.styleValue != 0 )
			return;
		bool inReach = false;
		for ( const auto &r : reach ) {
			const gvec3 d = tx.pos - r.first;
			if ( gdot( d, d ) <= r.second * r.second ) { inReach = true; break; }
		}
		if ( !inReach )
			return;
		gvec3 add;
		gi_direct_point( bake, *lightGrid, tx.pos, tx.normal, tx.faceNormal, (uint32_t)i * 2654435761u, tx.size,
			[&]( int group, const gvec3 &rgb ) {
				if ( group >= 0 && group < (int)bakeGroup.size() && bakeGroup[group] )
					add += rgb * groupScale[group];
			} );
		bake.liveDirect[i] += add;
	}, true );
	gi_build_bounce_maps( bake, live, true, exposure, intensity );
	dg_print( "DevoGI: %d coloured lamps without a mask channel baked in (they would shine through walls)\n", (int)reach.size() );
}

/*
The light directions (see dgLiveLighting::lightDir), per texel: x, y, z = the
direction towards the direct light times how one-sided it is, w = the direct light's
share of low spec's light there. Filled by DG_Bake for both bakes, then stored at the
bounce maps' size by gi_build_light_dir.
*/
static std::vector<float> gi_lowDirTexel;

static void gi_build_light_dir( giBake &bake, dgLiveLighting &live ) {
	live.lightDir.clear();
	const int bs = live.bouncePageSize;
	if ( gi_lowDirTexel.size() != bake.texels.size() * 4 || bs <= 0 )
		return;
	std::vector<float> vec( bake.owner.size() * 3, 0.0f ), share( bake.owner.size() * 3, 0.0f );
	for ( size_t i = 0; i < bake.texels.size(); i++ ) {
		const giTexel &tx = bake.texels[i];
		const size_t q = ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x;
		for ( int k = 0; k < 3; k++ )
			vec[q * 3 + k] = gi_lowDirTexel[i * 4 + k];
		share[q * 3] = gi_lowDirTexel[i * 4 + 3];
	}
	std::vector<char> filled;
	gi_dilate( bake, vec, &filled );
	gi_dilate( bake, share );
	const int f = DEVOGI_LM_SIZE / bs;
	live.lightDir.assign( (size_t)bake.numPages * bs * bs * 4, 0 );
	for ( int p = 0; p < bake.numPages; p++ ) {
		for ( int y = 0; y < bs; y++ ) {
			for ( int x = 0; x < bs; x++ ) {
				float s[4] = { 0, 0, 0, 0 };
				int n = 0;
				bool real = false;		// (as in gi_build_bounce_maps: real texels before padding)
				for ( int dy = 0; dy < f; dy++ )
					for ( int dx = 0; dx < f; dx++ )
						real = real || bake.owner[( (size_t)p * DEVOGI_LM_SIZE + y * f + dy ) * DEVOGI_LM_SIZE + x * f + dx] >= 0;
				for ( int dy = 0; dy < f; dy++ )
					for ( int dx = 0; dx < f; dx++ ) {
						const size_t q = ( (size_t)p * DEVOGI_LM_SIZE + y * f + dy ) * DEVOGI_LM_SIZE + x * f + dx;
						if ( !filled[q] || ( real && bake.owner[q] < 0 ) )
							continue;
						s[0] += vec[q * 3]; s[1] += vec[q * 3 + 1]; s[2] += vec[q * 3 + 2]; s[3] += share[q * 3];
						n++;
					}
				uint8_t *o = &live.lightDir[( ( (size_t)p * bs + y ) * bs + x ) * 4];
				if ( !n ) {
					o[0] = o[1] = o[2] = 128; o[3] = 0;
					continue;
				}
				for ( int k = 0; k < 3; k++ )
					o[k] = (uint8_t)Com_Clampi( 0, 255, (int)( ( s[k] / n * 0.5f + 0.5f ) * 255.0f + 0.5f ) );
				o[3] = (uint8_t)Com_Clampi( 0, 255, (int)( s[3] / n * 255.0f + 0.5f ) );
			}
		}
	}
	gi_lowDirTexel.clear();
	gi_lowDirTexel.shrink_to_fit();
	dg_print( "DevoGI: light directions for the normal maps stored (%dx%d)\n", bs, bs );
}

static void gi_build_live( giBake &bake, dgLiveLighting &live, const giLightGrid *lightGrid, bool relight, float exposure, float intensity,
	int rays, const std::vector<float> &groupScale ) {
	live = dgLiveLighting();
	live.relit = relight;
	gi_build_bounce_maps( bake, live, relight, exposure, intensity );
	gi_build_light_dir( bake, live );
	if ( relight ) {
		gi_build_fixtures( live, exposure, groupScale );
		gi_build_lamp_masks( bake, live );
		// (coloured lamps left without a mask channel stay live, as before - see
		// gi_bake_unmasked_colored, not used)
		// the masks' channel 3 (the first layer's alpha): the contact shadows (1 = open) -
		// the shader puts them on the light it draws live (lamps, the sun, reflections)
		const size_t npix = live.bounce.size() / 4;
		if ( !gi_contactBounce.empty() && live.lampMask.empty() )
			live.lampMask.assign( npix * 4 * dgLiveLighting::maskLayersMin, 0 );
		if ( npix > 0 && !live.lampMask.empty() && live.lampMask.size() % ( npix * 4 ) == 0 ) {
			for ( size_t p = 0; p < npix; p++ )
				live.lampMask[p * 4 + 3] = p < gi_contactBounce.size() ? gi_contactBounce[p] : 255;
		}
	}
	gi_contactBounce.clear();
	gi_contactBounce.shrink_to_fit();
	gi_build_probes( bake, live, intensity, rays, relight ? lightGrid : NULL, groupScale, exposure );
}

/*
===========================================================================
DG_Bake - the whole bake

Fills result with the new lightmap pages (128 * scale pixels each, in the
BSP's page order) and vertex colours. Returns false if the map can't be
baked (no lightmaps inside the BSP).
===========================================================================
*/

bool DG_Bake( const char *mapName, const byte *fileBase, const dgSettings &settings, int scale, dgResult &result )
{
	g_set = settings;
	const dheader_t *header = (const dheader_t *)fileBase;
	result = dgResult();
	gi_vertexColors.clear();
	gi_vertexLamps.clear();

	const int numDrawVerts = header->lumps[LUMP_DRAWVERTS].filelen / (int)sizeof( mapVert_t );

	const lump_t &ll = header->lumps[LUMP_LIGHTMAPS];
	const int srcPageBytes = DEVOGI_BSP_LM_SIZE * DEVOGI_BSP_LM_SIZE * 3;
	if ( ll.filelen < srcPageBytes )
		return false;	// maps with external lightmap images are not supported yet
	const int bspPages = ll.filelen / srcPageBytes;
	int numPages = bspPages;		// grows if surfaces that share a lightmap spot get their own
	const byte *srcLightmaps = fileBase + ll.fileofs;
	std::vector<byte> movedSrc;	// the BSP's lightmaps with those surfaces' old light moved along

	const int pageSize = DEVOGI_BSP_LM_SIZE * scale;
	const int pageBytes = pageSize * pageSize * 3;

	// ---- 2. bake ----
	const int startTime = dg_ms();
	const int rays = Com_Clampi( 8, 1024, g_set.rays );
	const int bounces = Com_Clampi( 1, 16, g_set.bounces );
	const float intensity = Q_max( 0.0f, g_set.intensity );

	giBake *bakePtr = new giBake();
	giBake &bake = *bakePtr;
	bake.numPages = numPages;

	// surface colours (how each material tints the light it reflects)
	{
		const lump_t &l = header->lumps[LUMP_SHADERS];
		const dshader_t *in = (const dshader_t *)( fileBase + l.fileofs );
		const int count = l.filelen / sizeof( dshader_t );
		bake.scene.shaders.resize( Q_max( 1, count ) );
		const float sat = Com_Clamp( 0.0f, 4.0f, g_set.saturation );
		for ( int i = 0; i < count; i++ ) {
			giShader &s = bake.scene.shaders[i];
			s.surfaceFlags = LittleLong( in[i].surfaceFlags );
			s.contentFlags = LittleLong( in[i].contentFlags );
			s.albedo = ( s.surfaceFlags & SURF_SKY ) ? gvec3() : gi_shader_albedo( in[i].shader );
			// averaged texture colours look muddy: a saturation boost makes colour bleeding visible
			const float lum = gi_luma( s.albedo );
			gvec3 c( lum + ( s.albedo.x - lum ) * sat, lum + ( s.albedo.y - lum ) * sat, lum + ( s.albedo.z - lum ) * sat );
			c = gmax( c, gvec3( 0, 0, 0 ) );
			const float m = Q_max( c.x, Q_max( c.y, c.z ) );
			if ( m > 0.9f )
				c = c * ( 0.9f / m );
			s.albedo = c;
		}
	}

	// the open sky: its light from its sky box images (or one colour), see gi_sky_setup.
	// At r_devoGI_sky 0.5 a white sky pixel gives 128 - shade outdoors then gets roughly
	// a fifth of full sunlight, like a clear day.
	{
		gvec3 tint( 1, 1, 1 );
		const lump_t &l = header->lumps[LUMP_SHADERS];
		const dshader_t *in = (const dshader_t *)( fileBase + l.fileofs );
		const int count = l.filelen / sizeof( dshader_t );
		int skyShader = -1;
		for ( int i = 0; i < count; i++ ) {
			if ( !( LittleLong( in[i].surfaceFlags ) & SURF_SKY ) )
				continue;
			if ( skyShader < 0 )
				skyShader = i;
			if ( gi_sky_sun_color( in[i].shader, tint ) ) {
				skyShader = i;
				break;
			}
		}
		gi_sky = giSky();
		gi_sky.scale = 256.0f * Q_max( 0.0f, g_set.sky );
		if ( skyShader >= 0 )
			gi_sky_setup( in[skyShader].shader, tint );
		bake.skyColor = gi_sky.uniform * gi_sky.scale;
		dg_print( "DevoGI: sky light from %s\n", gi_sky.images ? "its sky box images" : "one colour" );

		// big unlit surfaces glow with their own texture (see DG_ExtractLights)
		int glowing = 0;
		for ( int i = 0; i < count && i < (int)gi_emitTexture.size(); i++ ) {
			if ( gi_emitTexture[i].empty() )
				continue;
			byte *pic = NULL;
			int w = 0, h = 0;
			dg_load_image( gi_emitTexture[i].c_str(), &pic, &w, &h );
			if ( !pic || w <= 0 || h <= 0 ) {
				if ( pic )
					dg_free_image( pic );
				continue;
			}
			giShader &sh = bake.scene.shaders[i];
			sh.emitW = Q_min( w, 64 );
			sh.emitH = Q_min( h, 64 );
			sh.emit.assign( (size_t)sh.emitW * sh.emitH, gvec3() );
			for ( int y = 0; y < sh.emitH; y++ ) {
				for ( int x = 0; x < sh.emitW; x++ ) {
					// average the block of pixels this cell covers
					const int x0 = x * w / sh.emitW, x1 = Q_max( x0 + 1, ( x + 1 ) * w / sh.emitW );
					const int y0 = y * h / sh.emitH, y1 = Q_max( y0 + 1, ( y + 1 ) * h / sh.emitH );
					double r = 0, g = 0, b = 0;
					int n = 0;
					for ( int yy = y0; yy < y1; yy++ )
						for ( int xx = x0; xx < x1; xx++, n++ ) {
							const byte *px = &pic[( (size_t)yy * w + xx ) * 4];
							r += px[0]; g += px[1]; b += px[2];
						}
					sh.emit[(size_t)y * sh.emitW + x] = gvec3( (float)( r / n ), (float)( g / n ), (float)( b / n ) )
						* ( gi_sky.scale / 255.0f * ( i < (int)gi_emitScale.size() ? gi_emitScale[i] : 1.0f ) );
				}
			}
			dg_free_image( pic );
			glowing++;
		}
		if ( glowing )
			dg_print( "DevoGI: %d big unlit surfaces glow with their own texture\n", glowing );
	}

	COM_StripExtension( COM_SkipPath( (char *)mapName ), gi_progressMap, sizeof( gi_progressMap ) );
	gi_progressLastPrint = -100;
	gi_progress_stage( "Preparing geometry", 0.0f, 0.03f );

	gi_build_geometry( bake.scene, fileBase, header );
	gi_build_bvh( bake.scene );	// (the lightmap moves below don't change the tree)
	// (every surface keeps the same resolution: no extra detail for some, detail = none)
	numPages = gi_unshare_lightmaps( bake.scene, srcLightmaps, bspPages, std::vector<int>(),
		result.lightmapMoves, movedSrc );
	if ( numPages > bspPages ) {
		srcLightmaps = movedSrc.data();
		bake.numPages = numPages;
		dg_print( "DevoGI: %d surfaces shared a lightmap spot with another one, they get their own on %d new page%s\n",
			(int)result.lightmapMoves.size(), numPages - bspPages, numPages - bspPages > 1 ? "s" : "" );
	}
	const int outBytes = numPages * pageBytes;

	// the GPU tracer: the BVH and the triangles go to the GPU once, then the bounce
	// light (the bulk of the work) is traced there in big batches
	gi_gpuActive = false;
	if ( g_set.gpu ) {
		const giScene &sc = bake.scene;
		std::vector<float> nodes( sc.nodes.size() * 8 ), tris( sc.triIndex.size() * 12 );
		for ( size_t i = 0; i < sc.nodes.size(); i++ ) {
			const giBVHNode &nd = sc.nodes[i];
			float *o = &nodes[i * 8];
			int32_t left = nd.left, cnt = nd.count;
			o[0] = nd.mins.x; o[1] = nd.mins.y; o[2] = nd.mins.z; memcpy( &o[3], &left, 4 );
			o[4] = nd.maxs.x; o[5] = nd.maxs.y; o[6] = nd.maxs.z; memcpy( &o[7], &cnt, 4 );
		}
		for ( size_t k = 0; k < sc.triIndex.size(); k++ ) {
			const int32_t ti = sc.triIndex[k];
			const giTri &t = sc.tris[ti];
			const bool blocks = sc.surfs[t.surf].occluder || sc.surfs[t.surf].sky;
			float *o = &tris[k * 12];
			o[0] = t.v0.x; o[1] = t.v0.y; o[2] = t.v0.z; memcpy( &o[3], &ti, 4 );
			o[4] = t.e1.x; o[5] = t.e1.y; o[6] = t.e1.z; o[7] = blocks ? 1.0f : 0.0f;
			// which side of e1 x e2 is the front: lets the GPU spot back faces for free
			o[8] = t.e2.x; o[9] = t.e2.y; o[10] = t.e2.z; o[11] = gdot( gcross( t.e1, t.e2 ), t.n ) > 0 ? 1.0f : -1.0f;
		}
		gi_gpuActive = DG_GpuBegin( nodes.data(), sc.nodes.size(), tris.data(), sc.triIndex.size(),
			[]( const char *text ) { dg_print( "%s", text ); } );
	}
	gi_build_bsp_owner( bake );		// at the BSP's own 128 resolution
	gi_lmSize = pageSize;
	gi_load_normal_maps( bake.scene, fileBase );
	gi_build_texels( bake );		// at bake resolution, normal maps included
	gi_normalMaps.clear();
	gi_normalMaps.shrink_to_fit();

	// typical texel size: the base for every smoothing radius
	{
		std::vector<float> sizes;
		sizes.reserve( bake.texels.size() / 16 + 1 );
		for ( size_t i = 0; i < bake.texels.size(); i += 16 )
			sizes.push_back( bake.texels[i].size );
		if ( !sizes.empty() ) {
			std::nth_element( sizes.begin(), sizes.begin() + sizes.size() / 2, sizes.end() );
			bake.texelSize = Com_Clamp( 0.5f, 64.0f, sizes[sizes.size() / 2] );
		} else {
			bake.texelSize = 16.0f / scale;
		}
	}

	dg_print( "DevoGI: baking %s: %d lightmap pages at %dx%d, %d texels (~%.1f units), %d triangles, %d rays x %d bounces\n",
		mapName, numPages, pageSize, pageSize, (int)bake.texels.size(), bake.texelSize, (int)bake.scene.tris.size(), rays, bounces );

	gi_progress_stage( "Keeping samples out of walls", 0.03f, 0.02f );
	// developer aid: DEVOGI_DEBUG_SURF=<surface number> prints that surface's sample
	// points (the first 12, or with DEVOGI_DEBUG_ROW=<y> those in that lightmap row)
	auto debugSurf = [&]( const char *when ) {
		const char *env = getenv( "DEVOGI_DEBUG_SURF" );
		if ( !env )
			return;
		const int want = atoi( env );
		const char *rowEnv = getenv( "DEVOGI_DEBUG_ROW" );
		const int row = rowEnv ? atoi( rowEnv ) : -1;
		// DEVOGI_DEBUG_NEAR="x y z r": only the texels within r units of that point
		const char *nearEnv = getenv( "DEVOGI_DEBUG_NEAR" );
		float nearP[4] = { 0, 0, 0, -1 };
		if ( nearEnv )
			sscanf( nearEnv, "%f %f %f %f", &nearP[0], &nearP[1], &nearP[2], &nearP[3] );
		int shown = 0;
		for ( size_t i = 0; i < bake.texels.size() && shown < ( nearP[3] > 0 ? 40000 : row >= 0 ? 64 : 12 ); i++ ) {
			const giTexel &tx = bake.texels[i];
			if ( ( want >= 0 && tx.surf != want ) || ( row >= 0 && tx.y != row ) )
				continue;
			if ( nearP[3] > 0 ) {
				const gvec3 d = tx.pos - gvec3( nearP[0], nearP[1], nearP[2] );
				if ( gdot( d, d ) > nearP[3] * nearP[3] )
					continue;
			}
			const size_t px = ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x;
			dg_print( "DevoGI debug %s: surf %d texel %d,%d pos (%.1f %.1f %.1f) n (%.2f %.2f %.2f) face (%.2f %.2f %.2f) edge %d size %.2f light %.1f\n",
				when, tx.surf, tx.x, tx.y, tx.pos.x, tx.pos.y, tx.pos.z, tx.normal.x, tx.normal.y, tx.normal.z,
				tx.faceNormal.x, tx.faceNormal.y, tx.faceNormal.z, tx.edge ? 1 : 0, tx.size,
				bake.light.size() > px * 3 ? bake.light[px * 3] : -1.0f );
			dg_print( "    buried %d  sunVis %.2f\n", tx.buried ? 1 : 0, i < bake.sunVis.size() ? bake.sunVis[i] : -1.0f );
			if ( bake.indirect.size() > i * 4 && bake.direct.size() > px * 3 )
				dg_print( "    direct %.1f %.1f %.1f  bounce %.1f %.1f %.1f  open %.2f\n",
					bake.direct[px * 3], bake.direct[px * 3 + 1], bake.direct[px * 3 + 2],
					bake.indirect[i * 4], bake.indirect[i * 4 + 1], bake.indirect[i * 4 + 2], bake.indirect[i * 4 + 3] );
			shown++;
		}
		if ( !shown )
			dg_print( "DevoGI debug %s: surf %d has no texels\n", when, want );
		// DEVOGI_DEBUG_GUTTER: for those texels, the page pixels right next to them that
		// belong to another surface far away (what texture filtering blends in at an edge)
		if ( getenv( "DEVOGI_DEBUG_GUTTER" ) && nearP[3] > 0 && !strcmp( when, "lit" ) ) {
			int found = 0;
			for ( size_t i = 0; i < bake.texels.size() && found < 200; i++ ) {
				const giTexel &tx = bake.texels[i];
				const gvec3 d = tx.pos - gvec3( nearP[0], nearP[1], nearP[2] );
				if ( gdot( d, d ) > nearP[3] * nearP[3] )
					continue;
				for ( int dy = -1; dy <= 1; dy++ )
					for ( int dx = -1; dx <= 1; dx++ ) {
						const int xx = tx.x + dx, yy = tx.y + dy;
						if ( ( !dx && !dy ) || xx < 0 || yy < 0 || xx >= DEVOGI_LM_SIZE || yy >= DEVOGI_LM_SIZE )
							continue;
						const size_t q = ( (size_t)tx.page * DEVOGI_LM_SIZE + yy ) * DEVOGI_LM_SIZE + xx;
						const int o = bake.owner[q];
						if ( o < 0 ) {
							const float own = bake.light[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3 + 1];
							if ( bake.light[q * 3 + 1] > own * 1.3f + 3.0f ) {
								dg_print( "DevoGI gutter: surf %d texel %d,%d (%.0f %.0f %.0f) next to empty pixel %d,%d with light %.1f, ours %.1f\n",
									tx.surf, tx.x, tx.y, tx.pos.x, tx.pos.y, tx.pos.z, xx, yy, bake.light[q * 3 + 1], own );
								found++;
							}
							continue;
						}
						const giTexel &ot = bake.texels[o];
						const gvec3 w = ot.pos - tx.pos;
						if ( ot.surf == tx.surf || gdot( w, w ) < 32.0f * 32.0f )
							continue;
						dg_print( "DevoGI gutter: surf %d texel %d,%d (%.0f %.0f %.0f) next to surf %d at (%.0f %.0f %.0f), its bounce %.1f, ours %.1f\n",
							tx.surf, tx.x, tx.y, tx.pos.x, tx.pos.y, tx.pos.z, ot.surf, ot.pos.x, ot.pos.y, ot.pos.z,
							bake.indirect[(size_t)o * 4 + 1], bake.indirect[i * 4 + 1] );
						found++;
					}
			}
			dg_print( "DevoGI gutter: %d far neighbours\n", found );
			// every surface with a corner near the point: its BSP type, shader and lightmap
			{
				const dsurface_t *dsf = (const dsurface_t *)( fileBase + header->lumps[LUMP_SURFACES].fileofs );
				const dshader_t *dsh = (const dshader_t *)( fileBase + header->lumps[LUMP_SHADERS].fileofs );
				std::vector<char> seen( bake.scene.surfs.size(), 0 );
				for ( const giTri &t : bake.scene.tris ) {
					if ( seen[t.surf] )
						continue;
					bool nearTri = false;
					for ( int k = 0; k < 3; k++ ) {
						const gvec3 d = bake.scene.verts[t.vert[k]].xyz - gvec3( nearP[0], nearP[1], nearP[2] );
						if ( gdot( d, d ) <= nearP[3] * nearP[3] ) nearTri = true;
					}
					if ( !nearTri )
						continue;
					seen[t.surf] = 1;
					const dsurface_t &d = dsf[t.surf];
					dg_print( "DevoGI near surface %d: type %d lightmap %d shader %s normal (%.2f %.2f %.2f)\n", t.surf, LittleLong( d.surfaceType ),
						LittleLong( d.lightmapNum[0] ), dsh[LittleLong( d.shaderNum )].shader, t.n.x, t.n.y, t.n.z );
				}
			}
			// DEVOGI_DEBUG_UVSURF=n: where surface n's corners sample the page, and whose texels are there
			if ( const char *uvs = getenv( "DEVOGI_DEBUG_UVSURF" ) ) {
				const int us = atoi( uvs );
				for ( const giTri &t : bake.scene.tris ) {
					if ( t.surf != us )
						continue;
					for ( int k = 0; k < 3; k++ ) {
						const giVert &v = bake.scene.verts[t.vert[k]];
						const int page = bake.scene.surfs[us].lightmapNum[0];
						const float fx = v.lm[0][0] * DEVOGI_LM_SIZE, fy = v.lm[0][1] * DEVOGI_LM_SIZE;
						const int x = Com_Clampi( 0, DEVOGI_LM_SIZE - 1, (int)fx ), y = Com_Clampi( 0, DEVOGI_LM_SIZE - 1, (int)fy );
						const size_t q = ( (size_t)page * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x;
						const int o = bake.owner[q];
						dg_print( "DevoGI uv: surf %d vert (%.0f %.0f %.0f) page %d at %.2f,%.2f: owner surf %d, light %.1f %.1f %.1f\n",
							us, v.xyz.x, v.xyz.y, v.xyz.z, page, fx, fy, o >= 0 ? bake.texels[o].surf : -1,
							bake.light[q * 3], bake.light[q * 3 + 1], bake.light[q * 3 + 2] );
					}
				}
				int x0 = 99999, x1 = -1, y0 = 99999, y1 = -1, pg = -1;
				for ( const giTexel &tx : bake.texels )
					if ( tx.surf == us ) {
						x0 = Q_min( x0, tx.x ); x1 = Q_max( x1, tx.x ); y0 = Q_min( y0, tx.y ); y1 = Q_max( y1, tx.y ); pg = tx.page;
					}
				dg_print( "DevoGI uv: surf %d texels on page %d, x %d..%d, y %d..%d\n", us, pg, x0, x1, y0, y1 );
				if ( pg >= 0 ) {
					const int my = ( y0 + y1 ) / 2;
					for ( int x = x0 - 4; x <= x1 + 4; x++ ) {
						if ( x < 0 || x >= DEVOGI_LM_SIZE ) continue;
						const size_t q = ( (size_t)pg * DEVOGI_LM_SIZE + my ) * DEVOGI_LM_SIZE + x;
						const int o = bake.owner[q];
						dg_print( "DevoGI uv:   x %d y %d owner surf %d at (%.0f %.0f %.0f) bounce %.1f sunVis %.2f\n", x, my, o >= 0 ? bake.texels[o].surf : -1,
							o >= 0 ? bake.texels[o].pos.x : 0.0f, o >= 0 ? bake.texels[o].pos.y : 0.0f, o >= 0 ? bake.texels[o].pos.z : 0.0f,
							o >= 0 ? bake.indirect[(size_t)o * 4 + 1] : -1.0f, o >= 0 && (size_t)o < bake.sunVis.size() ? bake.sunVis[o] : -1.0f );
					}
				}
			}
		}
	};
	debugSurf( "placed" );
	gi_fix_texel_positions( bake );
	debugSurf( "fixed" );

	// world-space neighbourhoods of all texels (for smoothing the direct light)
	std::vector<gvec3> texelPos( bake.texels.size() );
	std::vector<int> allTexels( bake.texels.size() );
	for ( size_t i = 0; i < bake.texels.size(); i++ ) {
		texelPos[i] = bake.texels[i].pos;
		allTexels[i] = (int)i;
	}
	// final smoothing grows with the anti-aliasing setting
	const float directRadius = bake.texelSize * ( 1.0f + Com_Clamp( 0.25f, 4.0f, g_set.aa ) );
	giSpatialHash texelHash;
	texelHash.build( texelPos, allTexels, directRadius );

	// the old light, enlarged: kept for switchable light styles, and the brightness reference
	gi_upsample_direct( bake, srcLightmaps );

	// ---- direct light, traced from the map's own lights ----
	const bool relight = g_set.relight && ( !gi_lights.empty() || gi_hasSun );
	gi_relit = relight;
	giLightGrid lightGrid;
	std::vector<float> origLuma;		// old lightmap brightness per texel
	std::vector<float> groupScale;		// calibrated strength per light group
	std::vector<gvec3> sunDirect;		// the sun's share of each texel's direct light (calibrated)
	std::vector<gvec3> coloredDirect;	// the coloured lamps' share (high spec draws them live)
	// where the direct light comes from - each light's direction, weighted by its
	// brightness (see dgLiveLighting::lightDir): both bakes keep it, so high spec has its
	// own and needs no low spec bake for the relief of its baked light
	const bool wantDir = g_set.relight;
	std::vector<gvec3> lightDirSum;
	gi_lowDirTexel.clear();
	// lampBoost stretches the lamps' reach for this bake only; their own radius comes back after
	struct radiusRestore_t {
		std::vector<float> saved;
		~radiusRestore_t() {
			for ( size_t i = 0; i < saved.size() && i < gi_lights.size(); i++ )
				gi_lights[i].radius = saved[i];
		}
	} radiusRestore;
	if ( relight ) {
		gi_build_light_grid( lightGrid );
		const size_t n = bake.texels.size();
		origLuma.assign( n, 0.0f );
		for ( size_t i = 0; i < n; i++ ) {
			const giTexel &tx = bake.texels[i];
			const float *px = &bake.direct[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
			origLuma[i] = gi_luma( gvec3( px[0], px[1], px[2] ) );
		}

		// developer aid: DEVOGI_DEBUG_ORIG prints the old lightmap's brightness averaged per surface
		if ( getenv( "DEVOGI_DEBUG_ORIG" ) ) {
			std::vector<double> sum( bake.scene.surfs.size(), 0.0 );
			std::vector<int> cnt( bake.scene.surfs.size(), 0 );
			for ( size_t i = 0; i < n; i++ ) {
				sum[bake.texels[i].surf] += origLuma[i];
				cnt[bake.texels[i].surf]++;
			}
			for ( size_t k = 0; k < sum.size(); k++ )
				if ( cnt[k] )
					dg_print( "DevoGI orig: surf %d texels %d mean %.2f\n", (int)k, cnt[k], sum[k] / cnt[k] );
		}
		gi_progress_stage( "Matching lamp brightness", 0.05f, 0.07f );
		gi_calibrate( bake, lightGrid, origLuma, groupScale );

		/*
		lampBoost: the lamps brighter than the original map, and reaching further. The
		calibration above matched them to the original first; now every lamp group (not
		the sun) is 'lampBoost' times stronger, and its reach grows by the square root -
		as far as light that much stronger stays visible - so it isn't cut off early.
		*/
		const float lampBoost = Com_Clamp( 0.25f, 4.0f, g_set.lampBoost );
		if ( lampBoost != 1.0f ) {
			const float reachScale = sqrtf( lampBoost );
			radiusRestore.saved.resize( gi_lights.size() );
			for ( size_t i = 0; i < gi_lights.size(); i++ ) {
				radiusRestore.saved[i] = gi_lights[i].radius;
				gi_lights[i].radius *= reachScale;
			}
			gi_build_light_grid( lightGrid );
			for ( size_t g = 0; g < groupScale.size(); g++ )
				if ( (int)g != gi_sunGroup )
					groupScale[g] *= lampBoost;
		}

		gi_progress_stage( "Direct light and soft shadows", 0.12f, 0.33f );
		std::vector<gvec3> directLight( n );
		sunDirect.assign( n, gvec3() );
		coloredDirect.assign( n, gvec3() );
		if ( wantDir )
			lightDirSum.assign( n, gvec3() );
		bake.sunVis.assign( n, 0.0f );
		// which calibration groups are coloured lamps (every lamp of a group shares a colour)
		std::vector<char> groupColored( groupScale.size(), 0 );
		// (none any more: high spec bakes coloured lamps and fire like every other lamp, with
		// their soft shadows, and draws only their highlights live - see DG_FixtureColored)
		(void)gi_is_colored;
		// the sun's visibility: what arrived, divided by what would arrive with nothing in
		// the way (a real-time renderer draws the sun live and uses this as its shadow)
		auto sunVisOf = [&]( int i, const gvec3 &sun ) {
			if ( !gi_hasSun )
				return 0.0f;
			const float full = gi_luma( gi_sunColor ) * gi_sunIntensity * gdot( bake.texels[i].normal, gi_sunDir );
			return full > 1e-4f ? Com_Clamp( 0.0f, 1.0f, gi_luma( sun ) / full ) : 0.0f;
		};
		const int directStart = dg_ms();
		const bool directOnGpu = gi_gpuActive && gi_gpuDirect;
		if ( directOnGpu ) {
			// on the graphics card, in big batches of rays (see gi_direct_gpu)
			std::vector<gvec3> sunRaw( n );
			gi_direct_gpu( bake, lightGrid, [&]( int i, int group, const gvec3 &rgb ) {
				directLight[i] += rgb * groupScale[group];
				if ( wantDir )
					lightDirSum[i] += gi_emitDir * gi_luma( rgb * groupScale[group] );
				if ( group == gi_sunGroup )
					sunRaw[i] += rgb;
				else if ( groupColored[group] )
					coloredDirect[i] += rgb * groupScale[group];
			} );
			for ( size_t i = 0; i < n; i++ ) {
				sunDirect[i] = sunRaw[i] * groupScale[gi_sunGroup];
				bake.sunVis[i] = sunVisOf( (int)i, sunRaw[i] );
			}
		} else {
			gi_parallel_for( (int)n, [&]( int i ) {
				const giTexel &tx = bake.texels[i];
				if ( tx.styleValue != 0 )
					return;	// switchable lamps keep their original light
				gvec3 total, sun, colored, dsum;
				gi_direct_point( bake, lightGrid, tx.pos, tx.normal, tx.faceNormal, (uint32_t)i * 2654435761u, tx.size,
					[&]( int group, const gvec3 &rgb ) {
						total += rgb * groupScale[group];
						if ( wantDir )
							dsum += gi_emitDir * gi_luma( rgb * groupScale[group] );
						if ( group == gi_sunGroup )
							sun += rgb;
						else if ( groupColored[group] )
							colored += rgb * groupScale[group];
					} );
				directLight[i] = total;
				coloredDirect[i] = colored;
				if ( wantDir )
					lightDirSum[i] = dsum;
				sunDirect[i] = sun * groupScale[gi_sunGroup];
				bake.sunVis[i] = sunVisOf( i, sun );
			}, true );
		}
		dg_print( "DevoGI: direct light from %d lights done on the %s (%.1fs)\n", (int)gi_lights.size(),
			directOnGpu ? "GPU" : "CPU", ( dg_ms() - directStart ) / 1000.0f );
		debugSurf( "sun, before smoothing" );
		gi_world_smooth( bake, texelHash, bake.sunVis, directRadius );
		debugSurf( "sun, smoothed" );

		// gentle world-space smoothing: soft, anti-aliased shadow edges with no polygon seams
		gi_world_smooth( bake, texelHash, directLight, directRadius );
		gi_world_smooth( bake, texelHash, sunDirect, directRadius );
		gi_world_smooth( bake, texelHash, coloredDirect, directRadius );
		if ( wantDir )
			gi_world_smooth( bake, texelHash, lightDirSum, directRadius );

		for ( size_t i = 0; i < n; i++ ) {
			const giTexel &tx = bake.texels[i];
			if ( tx.styleValue != 0 )
				continue;
			float *px = &bake.direct[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
			px[0] = directLight[i].x; px[1] = directLight[i].y; px[2] = directLight[i].z;
		}
		dg_print( "DevoGI: direct light from %d lights%s done (%.1fs)\n",
			(int)gi_lights.size(), gi_hasSun ? " and the sun" : "", ( dg_ms() - startTime ) / 1000.0f );
	}
	else if ( g_set.entityLights ) {
		// can't relight: keep the old light, but add any light entities still in the BSP
		std::vector<giPointLight> lights;
		const lump_t &le = header->lumps[LUMP_ENTITIES];
		gi_parse_lights( (const char *)( fileBase + le.fileofs ), le.filelen, lights );
		if ( !lights.empty() ) {
			const giScene &scene = bake.scene;
			gi_parallel_for( (int)bake.texels.size(), [&]( int i ) {
				const giTexel &tx = bake.texels[i];
				if ( tx.styleValue != 0 )
					return;
				gvec3 sum;
				const gvec3 o = tx.pos + tx.normal * 0.5f;
				for ( const giPointLight &l : lights ) {
					gvec3 d = l.origin - o;
					float dist2 = gdot( d, d );
					if ( dist2 > l.radius * l.radius || dist2 < 1.0f )
						continue;
					float dist = sqrtf( dist2 );
					d = d * ( 1.0f / dist );
					float cosT = gdot( d, tx.normal );
					if ( cosT <= 0 )
						continue;
					giHit hit;
					if ( gi_trace( scene, o, d, dist - 1.0f, hit, true ) )
						continue;
					float atten = l.linear ? Q_max( 0.0f, 1.0f - dist / l.radius ) : 1.0f / dist2;
					sum += l.color * ( atten * cosT );
				}
				float *px = &bake.direct[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
				// the old lightmap may already hold these lights: keep the brighter, never add twice
				px[0] = Q_max( px[0], sum.x );
				px[1] = Q_max( px[1], sum.y );
				px[2] = Q_max( px[2], sum.z );
			} );
		}
	}

	// ---- bounce light ----
	// grid points for gathering: one texel every few, in each lightmap direction
	const int stride = Q_max( 1, pageSize / ( DEVOGI_BSP_LM_SIZE * 2 ) );
	std::vector<int> gridPoints;
	for ( size_t i = 0; i < bake.texels.size(); i++ ) {
		const giTexel &tx = bake.texels[i];
		if ( ( tx.x % stride ) == 0 && ( tx.y % stride ) == 0 )
			gridPoints.push_back( (int)i );
	}
	const float bounceRadius = bake.texelSize * stride * 2.5f;
	// the wide blur of the bounce light: three passes of 32 units at 8x (about 55 units
	// in all), never less than 24 units per pass at low resolutions
	// wide and soft: three passes of 32-64 units (about 90 in all). The lamps' own light and
	// the sun's are added after this blur, so their shadows stay crisp; only bounce light -
	// the sky's and the lamps' - spreads this far.
	gi_bounceBlurRadius = Com_Clamp( 32.0f, 64.0f, bake.texelSize * stride * 5.0f );
	giSpatialHash gridHash;
	gridHash.build( texelPos, gridPoints, bounceRadius );

	/*
	The bounce light, in one of two ways - each bake is made for one kind of lighting
	(the cache file names them apart: <map>_LO_GI.DAT and <map>_HI_GI.DAT):
	  - Full bake (r_devoGI_live 0): direct light from the lamps and the sun, bounced
	    'bounces' times. Everything is baked; the GPU only reads the lightmaps.
	  - Live bake (r_devoGI_live 1, g_set.liveOnly): the renderer draws the sun and the
	    lamps itself and takes only the bounce light from the bake (the live layer):
	      1. sky and lamps: starts from the direct light without the sun, the sky
	         all around 'liveSky' times stronger (it lights the shade, like a skylight),
	         bounced 'liveBounces' times;
	      2. the sun's bounce: starts from the sun's direct light alone (no sky, glow
	         or old model light - those are in chain 1), a few bounces, then spread
	         very wide (sunBounceBlur): a pillow-soft warm fill that brings back the
	         sun's yellow and white without any visible shape;
	    the live layer is the sum of the two. The full bake's own chain is skipped.
	*/
	const bool liveOnly = relight && g_set.liveOnly;
	gi_gatherRound = 0;
	const int liveBounces = Com_Clampi( 1, 32, g_set.liveBounces );
	const int sunBounces = 4;
	const float fullSkyScale = gi_sky.scale;
	static char bounceStage[64];
	const float bounceBase = 0.45f, bounceSpan = 0.47f;

	// runs one chain of bounces from what is in bake.direct
	auto runChain = [&]( const char *name, int count, int &done, int total ) {
		bake.light = bake.direct;
		for ( int b = 0; b < count; b++, done++ ) {
			Com_sprintf( bounceStage, sizeof( bounceStage ), "%s %d of %d", name, b + 1, count );
			gi_progress_stage( bounceStage, bounceBase + bounceSpan * done / total, bounceSpan / total );
			// later bounces carry less and less energy, so fewer rays are enough for them
			const int bounceRays = b == 0 ? rays : ( b < 3 ? rays / 2 : rays / 4 );
			gi_gather( bake, gridHash, gridPoints, texelPos, bounceRadius, Q_max( 16, bounceRays ) );
			gi_compose( bake, intensity );
			dg_print( "DevoGI: %s %d/%d done (%.1fs)\n", name, b + 1, count, ( dg_ms() - startTime ) / 1000.0f );
		}
	};
	// the sun's part of the direct light, added to (sign 1) or taken out of (-1) bake.direct
	auto addSun = [&]( float sign, bool sunOnly ) {
		for ( size_t i = 0; i < bake.texels.size() && i < sunDirect.size(); i++ ) {
			const giTexel &tx = bake.texels[i];
			if ( tx.styleValue != 0 )
				continue;
			float *px = &bake.direct[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
			if ( sunOnly ) {
				px[0] = sunDirect[i].x; px[1] = sunDirect[i].y; px[2] = sunDirect[i].z;
			} else {
				px[0] = Q_max( 0.0f, px[0] + sign * sunDirect[i].x );
				px[1] = Q_max( 0.0f, px[1] + sign * sunDirect[i].y );
				px[2] = Q_max( 0.0f, px[2] + sign * sunDirect[i].z );
			}
		}
	};

	/*
	Low spec is high spec minus the live lights: it runs exactly high spec's bounce light
	(both chains, the same sky, bounces, colour and softening) and the same contact
	shadows, and then bakes every light source high spec draws live - the sun, white and
	coloured lamps, fire, flares, glowing strips and panels with their exact rectangles -
	on top of it, at the same exposure (see lowLikeHigh below). Only a map that can't be
	relit keeps the old single chain.
	*/
	const bool lowLikeHigh = relight && !liveOnly;
	int done = 0;
	if ( !relight ) {
		runChain( "Bounce light", bounces, done, bounces );
	} else {
		// a map without a sun (indoors) has no sun bounce: that chain would bounce nothing
		const int sunChain = gi_hasSun ? sunBounces : 0;
		const int total = sunChain + liveBounces;
		const std::vector<float> fullDirect = bake.direct;

		// 2. the sun's bounce, alone
		std::vector<gvec3> sunBounce( bake.texels.size() );
		if ( sunChain > 0 ) {
			std::fill( bake.direct.begin(), bake.direct.end(), 0.0f );
			addSun( 1.0f, true );
			gi_gatherSky = gi_gatherGlow = gi_gatherModels = false;
			runChain( "Sun bounce", sunChain, done, total );
			gi_gatherSky = gi_gatherGlow = gi_gatherModels = true;
			for ( size_t i = 0; i < bake.texels.size(); i++ )
				sunBounce[i] = gvec3( bake.indirect[i * 4], bake.indirect[i * 4 + 1], bake.indirect[i * 4 + 2] );
			// pillow soft: spread it far along the surfaces
			gi_wide_soften( bake, texelPos, sunBounce, Com_Clamp( 16.0f, 512.0f, g_set.sunBounceBlur ), stride * 4 );
		}

		// 1. sky and lamps, without the sun. The coloured lamps' bounce light is baked here
		// too: high spec draws only their direct light live. Left out, a red lamp lit
		// only what it shines on straight - a red ceiling light above a shaft left the
		// floor under it without a trace of red.
		bake.direct = fullDirect;
		addSun( -1.0f, false );
		gi_sky.scale = fullSkyScale * Q_max( 0.0f, g_set.liveSky );
		runChain( "Live bounce light", liveBounces, done, total );
		gi_sky.scale = fullSkyScale;

		// the live layer = both chains. The light the rest of the bake works with
		// (the exposure match against the original level, the vertex colours of map
		// models, the lightmaps in the file) is an estimate of the full bake instead: all
		// direct light, the sun's bounce, and the live chain at the normal sky strength
		// (its 'liveSky' times stronger sky would make everything look too bright to the
		// exposure match, which then darkened all live light, the sun included)
		const float skyBack = 1.0f / Q_max( 1.0f, g_set.liveSky );
		std::vector<float> liveLayer = bake.indirect;
		// the live layer is toned down a touch: under the live sun, surfaces open to the
		// whole bright sky (rooftops, tower tops) came out a little too bright
		const float liveTone = 0.9f;

		/*
		The map's light floor (worldspawn "_minlight"), as a soft fill on top of all the
		light above (see gi_floor_fill): dim corridors no light reaches stay dim but
		visible, as in the original, instead of black. Neutral grey, like q3map2's own
		minlight. It goes into the bounce layer, in both bakes.
		*/
		std::vector<float> floorFill;
		{
			const float minLight = gi_world_minlight( fileBase, header );
			const float floorLevel = minLight * GI_FLOOR_SHARE;
			if ( floorLevel > 0.0f ) {
				floorFill.assign( bake.texels.size(), 0.0f );
				int filled = 0;
				for ( size_t i = 0; i < bake.texels.size(); i++ ) {
					const giTexel &tx = bake.texels[i];
					const float *px = &fullDirect[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
					const float ao = Com_Clamp( 0.0f, 1.0f, bake.indirect[i * 4 + 3] );
					const gvec3 b( bake.indirect[i * 4 + 0] + sunBounce[i].x, bake.indirect[i * 4 + 1] + sunBounce[i].y,
						bake.indirect[i * 4 + 2] + sunBounce[i].z );
					const float lit = gi_luma( gvec3( px[0], px[1], px[2] ) ) + gi_luma( b ) * liveTone * intensity * gi_ao_factor( ao );
					floorFill[i] = gi_floor_fill( lit, floorLevel );
					filled += floorFill[i] > floorLevel * 0.5f ? 1 : 0;
				}
				dg_print( "DevoGI: light floor: minlight %.0f as a soft fill of up to %.0f (%.1f%% of the texels get more than half of it)\n",
					minLight, floorLevel, 100.0f * filled / Q_max( 1, (int)bake.texels.size() ) );
			}
		}
		for ( size_t i = 0; i < bake.texels.size(); i++ ) {
			liveLayer[i * 4 + 0] = ( liveLayer[i * 4 + 0] + sunBounce[i].x ) * liveTone;
			liveLayer[i * 4 + 1] = ( liveLayer[i * 4 + 1] + sunBounce[i].y ) * liveTone;
			liveLayer[i * 4 + 2] = ( liveLayer[i * 4 + 2] + sunBounce[i].z ) * liveTone;
			/*
			High spec's bounce light carries the colour of the light that bounced, as strongly
			as low spec's: its stronger sky fill (liveSky) diluted it to a neutral grey, and
			the reds and blues of a room were weaker than in low spec. The colour is pushed
			away from grey by its brightness-keeping share (luma stays the same).
			*/
			{
				float *c = &liveLayer[i * 4];
				const float l = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
				const float k = 1.35f;
				for ( int ch = 0; ch < 3; ch++ )
					c[ch] = Q_max( 0.0f, l + ( c[ch] - l ) * k );
			}
			bake.indirect[i * 4 + 0] = bake.indirect[i * 4 + 0] * skyBack + sunBounce[i].x;
			bake.indirect[i * 4 + 1] = bake.indirect[i * 4 + 1] * skyBack + sunBounce[i].y;
			bake.indirect[i * 4 + 2] = bake.indirect[i * 4 + 2] * skyBack + sunBounce[i].z;
		}
		// the light floor joins both, exactly as worked out (the bounce layer is shown
		// times its occlusion and strength, so it goes in divided by them)
		for ( size_t i = 0; i < floorFill.size(); i++ ) {
			const float ao = Com_Clamp( 0.0f, 1.0f, bake.indirect[i * 4 + 3] );
			const float k = intensity * gi_ao_factor( ao );
			if ( k <= 1e-4f )
				continue;
			const float g = floorFill[i] / k;
			for ( float *layer : { &liveLayer[i * 4], &bake.indirect[i * 4] } ) {
				layer[0] += g;
				layer[1] += g;
				layer[2] += g;
			}
		}
		bake.direct = fullDirect;
		gi_compose( bake, intensity );
		bake.indirect.swap( liveLayer );	// the live layer is what gi_build_bounce_maps stores

		// the lamps' direct light (all direct light but the sun's) goes into the live layer
		// too: lamps far away are drawn from it, with their soft baked shadows. Coloured
		// lamps stay out: high spec draws them live in full (their bounce light stays baked)
		// (low spec: all of the direct light is baked into the lightmaps instead, below)
		if ( !lowLikeHigh )
			bake.liveDirect.assign( bake.texels.size(), gvec3() );
		for ( size_t i = 0; i < bake.liveDirect.size() && i < sunDirect.size(); i++ ) {
			const giTexel &tx = bake.texels[i];
			if ( tx.styleValue != 0 )
				continue;
			const float *px = &fullDirect[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
			const gvec3 c = i < coloredDirect.size() ? coloredDirect[i] : gvec3();
			bake.liveDirect[i] = gvec3( Q_max( 0.0f, px[0] - sunDirect[i].x - c.x ), Q_max( 0.0f, px[1] - sunDirect[i].y - c.y ),
				Q_max( 0.0f, px[2] - sunDirect[i].z - c.z ) );
		}

		// small corners and ledges: contact shadows on all of it
		gi_progress_stage( "Contact shadows", 0.915f, 0.005f );
		gi_contact_ao( bake, texelHash, directRadius );
	}
	sunDirect.clear();
	sunDirect.shrink_to_fit();
	coloredDirect.clear();
	coloredDirect.shrink_to_fit();

	// buried texels (a floor running on under a wall) take the light of their nearest
	// visible neighbour, in the full bake and in the live bounce light
	{
		const std::vector<int> buriedSrc = gi_buried_sources( bake );
		int copied = 0;
		{
			// how many buried texels found no visible neighbour (they keep what they saw
			// inside the wall); with DEVOGI_DEBUG_NEAR, the ones there in detail
			int orphans = 0;
			float nearP[4] = { 0, 0, 0, -1 };
			if ( const char *nearEnv = getenv( "DEVOGI_DEBUG_NEAR" ) )
				sscanf( nearEnv, "%f %f %f %f", &nearP[0], &nearP[1], &nearP[2], &nearP[3] );
			for ( size_t i = 0; i < bake.texels.size(); i++ ) {
				const giTexel &tx = bake.texels[i];
				if ( !tx.buried )
					continue;
				if ( buriedSrc[i] < 0 )
					orphans++;
				if ( nearP[3] > 0 ) {
					const gvec3 d = tx.pos - gvec3( nearP[0], nearP[1], nearP[2] );
					if ( gdot( d, d ) <= nearP[3] * nearP[3] )
						dg_print( "DevoGI debug buried: texel %d surf %d page %d at %d,%d source %d, pixel owner %d\n", (int)i, tx.surf, tx.page, tx.x, tx.y,
							buriedSrc[i], bake.owner[( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x] );
				}
			}
			dg_print( "DevoGI: %d buried texels found no visible neighbour\n", orphans );
		}
		for ( size_t i = 0; i < bake.texels.size(); i++ ) {
			const int o = buriedSrc[i];
			if ( o < 0 )
				continue;
			const giTexel &tx = bake.texels[i], &ot = bake.texels[o];
			const size_t a = ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x;
			const size_t c = ( (size_t)ot.page * DEVOGI_LM_SIZE + ot.y ) * DEVOGI_LM_SIZE + ot.x;
			for ( int k = 0; k < 3; k++ )
				bake.light[a * 3 + k] = bake.light[c * 3 + k];
			if ( lowLikeHigh ) {	// (low spec's lightmaps are put together from it again below)
				for ( int k = 0; k < 3; k++ )
					bake.direct[a * 3 + k] = bake.direct[c * 3 + k];
			}
			if ( i < lightDirSum.size() && (size_t)o < lightDirSum.size() )
				lightDirSum[i] = lightDirSum[o];
			for ( int k = 0; k < 4; k++ )
				bake.indirect[i * 4 + k] = bake.indirect[(size_t)o * 4 + k];
			if ( !bake.sunVis.empty() )
				bake.sunVis[i] = bake.sunVis[o];
			if ( !bake.liveDirect.empty() )
				bake.liveDirect[i] = bake.liveDirect[o];
			/*
			And its contact shadow, padded: left at 1 (open), the row under a wall's foot drew
			a bright line right where the corner is darkest (texture filtering and the bounce
			maps' 2x2 blocks pull it onto the visible floor). It takes the darkest contact
			shadow of its surface's visible texels within 2 texels, so the corner's shadow
			runs on a little under the wall.
			*/
			if ( i < bake.contact.size() && (size_t)o < bake.contact.size() ) {
				float c = bake.contact[o];
				for ( int dy = -2; dy <= 2; dy++ ) {
					for ( int dx = -2; dx <= 2; dx++ ) {
						const int x = tx.x + dx, y = tx.y + dy;
						if ( x < 0 || y < 0 || x >= DEVOGI_LM_SIZE || y >= DEVOGI_LM_SIZE )
							continue;
						const int q = bake.owner[( (size_t)tx.page * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x];
						if ( q >= 0 && !bake.texels[q].buried && bake.texels[q].surf == tx.surf && (size_t)q < bake.contact.size() )
							c = Q_min( c, bake.contact[q] );
					}
				}
				bake.contact[i] = c;
			}
			copied++;
		}
		dg_print( "DevoGI: %d texels under walls take their light from the visible side\n", copied );

		/*
		Behind the wall: a floor runs on under a (curved patch) wall into the hollow behind
		it, where its texels are hidden from the room yet often see the sky and the sun. The
		texture filtering at the wall's foot reaches one of them and the live sun drew a
		thin sunlit line there; its own light and its open contact shadow left a fainter
		one. So every texel within 2 texels of a buried one that is cut off from that
		buried point's room side by a wall takes no more sun, light, bounce light and
		contact shadow than the room side has (only less, value by value: a real room on
		the far side is never brightened).
		*/
		{
			int hidden = 0;
			for ( size_t i = 0; i < bake.texels.size(); i++ ) {
				const int o = buriedSrc[i];
				if ( o < 0 )
					continue;
				const giTexel &tx = bake.texels[i];
				const gvec3 from = tx.pos + tx.faceNormal * 0.5f;
				for ( int dy = -2; dy <= 2; dy++ ) {
					for ( int dx = -2; dx <= 2; dx++ ) {
						const int x = tx.x + dx, y = tx.y + dy;
						if ( x < 0 || y < 0 || x >= DEVOGI_LM_SIZE || y >= DEVOGI_LM_SIZE )
							continue;
						const int q = bake.owner[( (size_t)tx.page * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x];
						if ( q < 0 || bake.texels[q].buried || bake.texels[q].surf != tx.surf )
							continue;
						const gvec3 to = bake.texels[q].pos + bake.texels[q].faceNormal * 0.5f;
						gvec3 d = to - from;
						const float len = sqrtf( gdot( d, d ) );
						giHit h;
						if ( len < 0.01f || !gi_trace( bake.scene, from, d * ( 1.0f / len ), len, h, true, 0.0f ) )
							continue;	// it sees the room side: not behind the wall
						const giTexel &qt = bake.texels[q], &ot = bake.texels[o];
						const size_t a = ( (size_t)qt.page * DEVOGI_LM_SIZE + qt.y ) * DEVOGI_LM_SIZE + qt.x;
						const size_t c = ( (size_t)ot.page * DEVOGI_LM_SIZE + ot.y ) * DEVOGI_LM_SIZE + ot.x;
						for ( int k = 0; k < 3; k++ ) {
							bake.light[a * 3 + k] = Q_min( bake.light[a * 3 + k], bake.light[c * 3 + k] );
							if ( lowLikeHigh )
								bake.direct[a * 3 + k] = Q_min( bake.direct[a * 3 + k], bake.direct[c * 3 + k] );
							bake.indirect[(size_t)q * 4 + k] = Q_min( bake.indirect[(size_t)q * 4 + k], bake.indirect[(size_t)o * 4 + k] );
						}
						if ( !bake.sunVis.empty() )
							bake.sunVis[q] = Q_min( bake.sunVis[q], bake.sunVis[o] );
						if ( !bake.liveDirect.empty() ) {
							gvec3 &L = bake.liveDirect[q];
							const gvec3 &S = bake.liveDirect[o];
							L.x = Q_min( L.x, S.x ); L.y = Q_min( L.y, S.y ); L.z = Q_min( L.z, S.z );
						}
						if ( (size_t)q < bake.contact.size() && (size_t)o < bake.contact.size() )
							bake.contact[q] = Q_min( bake.contact[q], bake.contact[o] );
						hidden++;
					}
				}
			}
			dg_print( "DevoGI: %d texels hidden behind walls keep no more light than the room side\n", hidden );
		}
		debugSurf( "buried copied" );
	}

	// ---- exposure: one factor for the whole map ----
	// The lamps were matched to the old lightmap *before* bounce light; with bounces on top
	// the level is a little brighter, so one overall factor brings it back to the original
	// brightness (and r_devoGI_exposure on top). A single factor can't create blotches.
	float exposure = Q_max( 0.0f, g_set.exposure );
	if ( relight ) {
		double on = 0, nn = 0;
		for ( size_t i = 0; i < bake.texels.size(); i++ ) {
			const giTexel &tx = bake.texels[i];
			if ( tx.styleValue != 0 || tx.edge )
				continue;
			const float *px = &bake.light[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
			const double nv = gi_luma( gvec3( px[0], px[1], px[2] ) );
			on += origLuma[i] * nv;
			nn += nv * nv;
		}
		const float match = nn > 0 ? Com_Clamp( 0.6f, 1.6f, (float)( on / nn ) ) : 1.0f;
		exposure *= match;

		/*
		The light guesser (gi_guess_lights), on the light as it stands now at this
		exposure, the light floor included. It changes none of it: its lights are only
		added further down, after the exposure is fixed. Worked out the same way in both
		bakes (before low spec's own touches below), so both get the same lights.
		*/
		std::vector<gvec3> guessLight, guessDir;
		{
			std::vector<float> ourLuma( bake.texels.size(), 0.0f );
			for ( size_t i = 0; i < bake.texels.size(); i++ ) {
				const giTexel &tx = bake.texels[i];
				const float *px = &bake.light[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
				ourLuma[i] = gi_luma( gvec3( px[0], px[1], px[2] ) ) * exposure;
			}
			if ( g_set.guessLights && gi_guess_lights( bake, fileBase, header, origLuma, ourLuma, guessLight, guessDir ) > 0 ) {
				// the same soft filter over the texels as all other direct light
				gi_world_smooth( bake, texelHash, guessLight, directRadius );
				gi_world_smooth( bake, texelHash, guessDir, directRadius );
			} else {
				guessLight.clear();
				guessDir.clear();
			}
		}
		/*
		Low spec has everything in its lightmaps. Next to high spec (same light, the sun
		drawn live) it looked a little darker and its corners flatter, so it gets a touch
		more brightness, and its ambient occlusion also darkens the direct light a little
		(high spec's live sun and lamps sit on bounce light whose occlusion shows clearly;
		in low spec the same occlusion drowned in the baked direct light).
		*/
		const float lowBright = 1.0f;	// (no extra brightness, as in the beta 0.0.1 release)
		const float lowAO = liveOnly ? 0.0f : 0.35f;
		for ( size_t i = 0; i < bake.texels.size(); i++ ) {
			const giTexel &tx = bake.texels[i];
			if ( tx.styleValue != 0 )
				continue;
			float *px = &bake.light[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
			const float ao = Com_Clamp( 0.0f, 1.0f, bake.indirect[i * 4 + 3] );
			const float k = exposure * lowBright * ( 1.0f - lowAO * ( 1.0f - ao ) );
			px[0] *= k; px[1] *= k; px[2] *= k;
		}
		exposure *= lowBright;		// map models' vertex colours below follow the lightmaps
		dg_print( "DevoGI: exposure x%.2f (match x%.2f, r_devoGI_exposure %.2f)\n", exposure, match, g_set.exposure );
		// DEVOGI_DEBUG_SUNLEVELS: sunlit levels per BSP surface type (1 brush face, 2 patch, 3 model):
		// the original lightmap, ours, and high spec's baked layer (bounce maps)
		if ( getenv( "DEVOGI_DEBUG_SUNLEVELS" ) ) {
			const dsurface_t *dsf = (const dsurface_t *)( fileBase + header->lumps[LUMP_SURFACES].fileofs );
			std::vector<float> lv[4][3];
			std::vector<float> parts[4][6];
			for ( size_t i = 0; i < bake.texels.size() && i < bake.sunVis.size(); i++ ) {
				const giTexel &tx = bake.texels[i];
				if ( tx.styleValue != 0 || bake.sunVis[i] < 0.5f )
					continue;
				const int ty = Com_Clampi( 0, 3, LittleLong( dsf[tx.surf].surfaceType ) );
				if ( getenv( "DEVOGI_DEBUG_FACING" ) ) {
					const float nz = tx.normal.z, want = (float)atof( getenv( "DEVOGI_DEBUG_FACING" ) );
					if ( want > 0 ? nz < want : fabsf( nz ) > -want )
						continue;
				}
				const float *px = &bake.light[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
				const float ao = Com_Clamp( 0.0f, 1.0f, bake.indirect[i * 4 + 3] );
				const float k = intensity * gi_ao_factor( ao ) * exposure;
				gvec3 bl( bake.indirect[i * 4] * k, bake.indirect[i * 4 + 1] * k, bake.indirect[i * 4 + 2] * k );
				if ( i < bake.liveDirect.size() )
					bl += bake.liveDirect[i] * exposure;
				lv[ty][0].push_back( origLuma[i] );
				parts[ty][0].push_back( gi_luma( gvec3( bake.indirect[i * 4], bake.indirect[i * 4 + 1], bake.indirect[i * 4 + 2] ) ) );
				parts[ty][1].push_back( ao );
				parts[ty][2].push_back( i < bake.liveDirect.size() ? gi_luma( bake.liveDirect[i] ) : 0.0f );
				parts[ty][3].push_back( i < bake.contact.size() ? bake.contact[i] : 1.0f );
				parts[ty][4].push_back( tx.size );
				parts[ty][5].push_back( gdot( tx.normal, tx.faceNormal ) );
				lv[ty][1].push_back( gi_luma( gvec3( px[0], px[1], px[2] ) ) );
				lv[ty][2].push_back( gi_luma( bl ) );
			}
			for ( int ty = 1; ty < 4; ty++ ) {
				if ( lv[ty][0].empty() )
					continue;
				for ( int k = 0; k < 3; k++ )
					std::sort( lv[ty][k].begin(), lv[ty][k].end() );
				auto pc = [&]( int k, float q ) { return lv[ty][k][(size_t)( q * ( lv[ty][k].size() - 1 ) )]; };
				dg_print( "DevoGI debug sunlit type %d, %d texels (luma): original p50 %.0f p90 %.0f p99 %.0f | our lightmaps p50 %.0f p90 %.0f p99 %.0f | baked layer p50 %.0f p90 %.0f p99 %.0f\n",
					ty, (int)lv[ty][0].size(), pc( 0, 0.5f ), pc( 0, 0.9f ), pc( 0, 0.99f ), pc( 1, 0.5f ), pc( 1, 0.9f ), pc( 1, 0.99f ),
					pc( 2, 0.5f ), pc( 2, 0.9f ), pc( 2, 0.99f ) );
				for ( int k = 0; k < 6; k++ )
					std::sort( parts[ty][k].begin(), parts[ty][k].end() );
				auto pp = [&]( int k, float q ) { return parts[ty][k][(size_t)( q * ( parts[ty][k].size() - 1 ) )]; };
				dg_print( "DevoGI debug   parts type %d: live layer raw p50 %.1f p90 %.1f | open p50 %.2f | lamps direct p50 %.1f | contact p50 %.2f | texel size p50 %.1f | normal vs face p10 %.2f p50 %.2f\n",
					ty, pp( 0, 0.5f ), pp( 0, 0.9f ), pp( 1, 0.5f ), pp( 2, 0.5f ), pp( 3, 0.5f ), pp( 4, 0.5f ), pp( 5, 0.1f ), pp( 5, 0.5f ) );
			}
		}
		if ( getenv( "DEVOGI_DEBUG_SUNLEVELS" ) ) {
			std::vector<float> o, u, m;
			for ( size_t i = 0; i < bake.texels.size() && i < bake.sunVis.size(); i++ ) {
				const giTexel &tx = bake.texels[i];
				if ( tx.styleValue != 0 || bake.sunVis[i] < 0.5f )
					continue;
				const float *px = &bake.light[( ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x ) * 3];
				o.push_back( origLuma[i] );
				u.push_back( gi_luma( gvec3( px[0], px[1], px[2] ) ) );
				m.push_back( Q_max( px[0], Q_max( px[1], px[2] ) ) );
			}
			for ( auto *v : { &o, &u, &m } )
				std::sort( v->begin(), v->end() );
			auto pc = [&]( const std::vector<float> &v, float q ) { return v.empty() ? 0.0f : v[(size_t)( q * ( v.size() - 1 ) )]; };
			dg_print( "DevoGI debug sunlit %d texels: original luma p50 %.0f p90 %.0f p99 %.0f max %.0f | ours luma p50 %.0f p90 %.0f p99 %.0f max %.0f | ours max channel p50 %.0f p90 %.0f p99 %.0f max %.0f\n",
				(int)o.size(), pc( o, 0.5f ), pc( o, 0.9f ), pc( o, 0.99f ), pc( o, 1.0f ), pc( u, 0.5f ), pc( u, 0.9f ), pc( u, 0.99f ), pc( u, 1.0f ),
				pc( m, 0.5f ), pc( m, 0.9f ), pc( m, 0.99f ), pc( m, 1.0f ) );
		}

		/*
		The guessed lights join the direct light now, at their worked-out brightness:
		divided by the exposure here, since the direct light is shown times the exposure.
		In both bakes: the direct light (low spec's lightmaps are put together from it
		below) and its direction (the normal map and parallax relief); high spec bakes
		them into its live layer like the lamps' own light (liveDirect), and into its
		full lightmaps (the fallback) right away. Buried texels take their visible
		neighbour's.
		*/
		if ( !guessLight.empty() && exposure > 1e-6f ) {
			const float inv = 1.0f / exposure;
			const std::vector<int> buriedSrc = gi_buried_sources( bake );
			for ( size_t i = 0; i < bake.texels.size(); i++ ) {
				const giTexel &tx = bake.texels[i];
				if ( tx.styleValue != 0 )
					continue;
				const size_t src = buriedSrc[i] >= 0 ? (size_t)buriedSrc[i] : i;
				const gvec3 g = guessLight[src];
				if ( g.x <= 0 && g.y <= 0 && g.z <= 0 )
					continue;
				const size_t pix = ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x;
				bake.direct[pix * 3 + 0] += g.x * inv;
				bake.direct[pix * 3 + 1] += g.y * inv;
				bake.direct[pix * 3 + 2] += g.z * inv;
				if ( i < lightDirSum.size() )
					lightDirSum[i] += guessDir[src] * inv;
				if ( i < bake.liveDirect.size() )
					bake.liveDirect[i] += g * inv;
				if ( !lowLikeHigh ) {
					const float contact = i < bake.contact.size() ? bake.contact[i] : 1.0f;
					float *px = &bake.light[pix * 3];
					px[0] += g.x * contact;
					px[1] += g.y * contact;
					px[2] += g.z * contact;
				}
			}
		}

		/*
		Low spec's lightmaps: what high spec shows, all baked. High spec's bounce light
		(the live layer, mixed in as gi_build_bounce_maps does) plus every light source's
		direct light with its soft shadows (what high spec draws live), at the same
		exposure, and the contact shadows over all of it (high spec puts them on its bounce
		light and on the live light alike).
		*/
		if ( lowLikeHigh ) {
			for ( size_t i = 0; i < bake.texels.size(); i++ ) {
				const giTexel &tx = bake.texels[i];
				if ( tx.styleValue != 0 )
					continue;
				const size_t pix = ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x;
				float *px = &bake.light[pix * 3];
				const float *dr = &bake.direct[pix * 3];
				const float ao = Com_Clamp( 0.0f, 1.0f, bake.indirect[i * 4 + 3] );
				const float bounceScale = intensity * gi_ao_factor( ao ) * exposure;
				const float contact = i < bake.contact.size() ? bake.contact[i] : 1.0f;
				for ( int k = 0; k < 3; k++ )
					px[k] = ( dr[k] * exposure + bake.indirect[i * 4 + k] * bounceScale ) * contact;
			}
			dg_print( "DevoGI: low spec lightmaps = high spec's bounce light and contact shadows + all light sources baked\n" );

		}
		/*
		Where the direct light comes from, and its share of the light (for the normal maps):
		the light of low spec's lightmaps - high spec's bounce light, contact shadows and all
		direct light - worked out the same way in both bakes. High spec turns its baked
		lamp light to the normal map by it (see devoInnerDir in gen_frag); it had to read it
		from the low spec bake before, at that bake's coarser resolution.
		*/
		if ( lightDirSum.size() == bake.texels.size() ) {
			gi_lowDirTexel.assign( bake.texels.size() * 4, 0.0f );
			for ( size_t i = 0; i < bake.texels.size(); i++ ) {
				const giTexel &tx = bake.texels[i];
				if ( tx.styleValue != 0 )
					continue;
				const size_t pix = ( (size_t)tx.page * DEVOGI_LM_SIZE + tx.y ) * DEVOGI_LM_SIZE + tx.x;
				const gvec3 dr( bake.direct[pix * 3], bake.direct[pix * 3 + 1], bake.direct[pix * 3 + 2] );
				const float dl = gi_luma( dr );
				const gvec3 &d = lightDirSum[i];
				const float len = sqrtf( gdot( d, d ) );
				if ( dl <= 1e-4f || len <= 1e-6f )
					continue;
				// the direction, as long as the light is one-sided (lights from opposite
				// sides cancel out: that light comes from all around)
				const float oneSided = Com_Clamp( 0.0f, 1.0f, len / dl );
				const gvec3 v = d * ( oneSided / len );
				const float contact = i < bake.contact.size() ? bake.contact[i] : 1.0f;
				// low spec's lightmap light here (as composed above; high spec composes it here)
				const float ao = Com_Clamp( 0.0f, 1.0f, bake.indirect[i * 4 + 3] );
				const float bounceScale = intensity * gi_ao_factor( ao ) * exposure;
				const gvec3 lowLight = ( dr * exposure + gvec3( bake.indirect[i * 4], bake.indirect[i * 4 + 1], bake.indirect[i * 4 + 2] ) * bounceScale ) * contact;
				const float all = gi_luma( lowLight );
				const float share = all > 1e-4f ? Com_Clamp( 0.0f, 1.0f, dl * exposure * contact / all ) : 0.0f;
				gi_lowDirTexel[i * 4 + 0] = v.x;
				gi_lowDirTexel[i * 4 + 1] = v.y;
				gi_lowDirTexel[i * 4 + 2] = v.z;
				gi_lowDirTexel[i * 4 + 3] = share;
			}
		}
	}

	gi_dilate( bake, bake.light );
	debugSurf( "lit" );

	// ---- vertex colours: models and rgbGen vertex stages ----
	{
		const lump_t &lv = header->lumps[LUMP_DRAWVERTS];
		const lump_t &ls = header->lumps[LUMP_SURFACES];
		const mapVert_t *dv = (const mapVert_t *)( fileBase + lv.fileofs );
		const dsurface_t *ds = (const dsurface_t *)( fileBase + ls.fileofs );
		const int numSurfs = ls.filelen / sizeof( dsurface_t );

		std::vector<int> list;						// vertices of vertex-lit models: traced
		std::vector<int> listSurf;					// ...and the surface each one belongs to
		std::vector<std::pair<int, int>> lmList;	// (vertex, surface) of lightmapped surfaces: sampled
		std::vector<char> mark( numDrawVerts, 0 );
		for ( int s = 0; s < numSurfs; s++ ) {
			if ( LittleLong( ds[s].surfaceType ) == MST_FLARE )
				continue;
			const int shader = LittleLong( ds[s].shaderNum );
			if ( shader >= 0 && shader < (int)bake.scene.shaders.size() && ( bake.scene.shaders[shader].surfaceFlags & SURF_SKY ) )
				continue;
			const int lmNum = LittleLong( ds[s].lightmapNum[0] );
			const bool vertexLit = lmNum == LIGHTMAP_BY_VERTEX;
			// lightmapped surfaces carry vertex colours too, used by shader stages with
			// rgbGen vertex / exactVertex (glass, decals, overlays): they follow the new light
			const bool lightmapped = lmNum >= 0 && lmNum < numPages && ds[s].lightmapStyles[0] == 0;
			if ( !vertexLit && !lightmapped )
				continue;
			const int first = LittleLong( ds[s].firstVert ), nv = LittleLong( ds[s].numVerts );
			for ( int v = first; v < first + nv && v < numDrawVerts; v++ ) {
				if ( v >= 0 && !mark[v] ) {
					mark[v] = 1;
					if ( vertexLit ) {
						list.push_back( v );
						listSurf.push_back( s );
					} else {
						lmList.push_back( std::make_pair( v, s ) );
					}
				}
			}
		}

		if ( !list.empty() || !lmList.empty() ) {
			gi_vertexColors.resize( (size_t)numDrawVerts * 4 );
			if ( relight && !list.empty() )
				gi_vertexLamps.assign( (size_t)numDrawVerts * 3, 0 );
			for ( int v = 0; v < numDrawVerts; v++ )
				memcpy( &gi_vertexColors[(size_t)v * 4], dv[v].color[0], 4 );

			// where each surface's light is now: surfaces that shared a lightmap spot moved
			std::vector<int> moveOf( numSurfs, -1 );
			for ( size_t m = 0; m < result.lightmapMoves.size(); m++ )
				moveOf[result.lightmapMoves[m].surf] = (int)m;

			// lightmapped surfaces: read the new lightmap at each vertex
			gi_parallel_for( (int)lmList.size(), [&]( int i ) {
				const int v = lmList[i].first, surf = lmList[i].second;
				int page = LittleLong( ds[surf].lightmapNum[0] );
				float u = LittleFloat( dv[v].lightmap[0][0] ), w = LittleFloat( dv[v].lightmap[0][1] );
				if ( moveOf[surf] >= 0 ) {
					const dgLightmapMove &m = result.lightmapMoves[moveOf[surf]];
					page = m.page;
					u = u * m.scale + m.dx / (float)DEVOGI_BSP_LM_SIZE;
					w = w * m.scale + m.dy / (float)DEVOGI_BSP_LM_SIZE;
				}
				const float fx = Com_Clamp( 0.0f, (float)( DEVOGI_LM_SIZE - 1 ), u * DEVOGI_LM_SIZE - 0.5f );
				const float fy = Com_Clamp( 0.0f, (float)( DEVOGI_LM_SIZE - 1 ), w * DEVOGI_LM_SIZE - 0.5f );
				const int x0 = (int)fx, y0 = (int)fy;
				const int x1 = Q_min( DEVOGI_LM_SIZE - 1, x0 + 1 ), y1 = Q_min( DEVOGI_LM_SIZE - 1, y0 + 1 );
				const float ax = fx - x0, ay = fy - y0;
				auto at = [&]( int x, int y, int k ) { return bake.light[( ( (size_t)page * DEVOGI_LM_SIZE + y ) * DEVOGI_LM_SIZE + x ) * 3 + k]; };
				float c[3];
				for ( int k = 0; k < 3; k++ )
					c[k] = ( at( x0, y0, k ) * ( 1 - ax ) + at( x1, y0, k ) * ax ) * ( 1 - ay ) + ( at( x0, y1, k ) * ( 1 - ax ) + at( x1, y1, k ) * ax ) * ay;
				gi_shoulder( c );
				for ( int k = 0; k < 3; k++ )
					gi_vertexColors[(size_t)v * 4 + k] = (byte)Com_Clampi( 0, 255, (int)( c[k] + 0.5f ) );
			} );

			// vertex-lit models (crates, ships, lamps...): the same direct and bounce light per vertex
			const float aoDirect = Com_Clamp( 0.0f, 1.0f, g_set.aoDirect );
			gi_progress_stage( "Models and vertex colours", 0.92f, 0.04f );
			// where each vertex samples its light: like lightmap texels, a vertex sunk into
			// a wall or the floor (models are often pushed into them) first steps out of it
			// and away from it, or it would see only the inside of that wall and come out dark
			std::vector<gvec3> samplePos( list.size() );
			gi_parallel_for( (int)list.size(), [&]( int i ) {
				giVert gv;
				gi_load_vert( gv, dv[list[i]] );
				samplePos[i] = gv.xyz;
				gi_fix_point( bake.scene, samplePos[i], gv.normal, 8.0f, listSurf[i] );
			} );

			// bounce light at every vertex first, all at once (four times the rays: a vertex
			// has no neighbours to average with)
			std::vector<float> gathered( list.size() * 4, 0.0f );
			{
				std::vector<giGatherJob> jobs( list.size() );
				for ( size_t i = 0; i < list.size(); i++ ) {
					giVert gv;
					gi_load_vert( gv, dv[list[i]] );
					jobs[i] = { samplePos[i], gv.normal, gv.normal, 0, (uint32_t)list[i] * 7919u + 13u, rays * 4, true, &gathered[i * 4] };
				}
				gi_gather_many( bake, jobs, false );
			}
			gi_parallel_for( (int)list.size(), [&]( int i ) {
				const int v = list[i];
				giVert gv;
				gi_load_vert( gv, dv[v] );
				const float *g = &gathered[(size_t)i * 4];
				const float ao = Com_Clamp( 0.0f, 1.0f, g[3] );
				const float bounceScale = intensity * gi_ao_factor( ao );
				float c[3];
				if ( relight ) {
					gvec3 total, lampsOnly;
					gi_direct_point( bake, lightGrid, samplePos[i], gv.normal, gv.normal, (uint32_t)v * 40503u + 7u, 0.0f,
						[&]( int group, const gvec3 &rgb ) {
							total += rgb * groupScale[group];
							if ( group != gi_sunGroup )
								lampsOnly += rgb * groupScale[group];
						} );
					/*
					High spec draws the sun live on a vertex-lit map model (a wall panel, a
					pipe), so it needs this light without the sun. It took that from the light
					probes, which blend the light of the room behind a wall in - a panel by a
					red-lit room glowed red - and drew the light sources live, with no lamp
					masks to stop them at walls. So the light without the sun is kept here,
					traced from the vertex itself: the light sources with their baked soft
					shadows, and the bounce light.
					*/
					if ( gi_vertexLamps.size() == (size_t)numDrawVerts * 3 ) {
						float l[3] = { lampsOnly.x * exposure + g[0] * bounceScale, lampsOnly.y * exposure + g[1] * bounceScale,
							lampsOnly.z * exposure + g[2] * bounceScale };
						gi_shoulder( l );
						for ( int k = 0; k < 3; k++ )
							gi_vertexLamps[(size_t)v * 3 + k] = (byte)Com_Clampi( 0, 255, (int)( l[k] + 0.5f ) );
					}
					// (the bounce light is gathered from surfaces that are already exposed,
					// so only the direct part gets the exposure factor)
					c[0] = total.x * exposure + g[0] * bounceScale;
					c[1] = total.y * exposure + g[1] * bounceScale;
					c[2] = total.z * exposure + g[2] * bounceScale;
				} else {
					const float directScale = 1.0f - aoDirect * ( 1.0f - ao );
					for ( int k = 0; k < 3; k++ )
						c[k] = dv[v].color[0][k] * directScale + g[k] * bounceScale;
				}
				gi_shoulder( c );
				for ( int k = 0; k < 3; k++ )
					gi_vertexColors[(size_t)v * 4 + k] = (byte)Com_Clampi( 0, 255, (int)( c[k] + 0.5f ) );
			}, true );
			dg_print( "DevoGI: lit %d vertices of models, %d vertex colours of lightmapped surfaces\n",
				(int)list.size(), (int)lmList.size() );
		}
	}

	// ---- the same lighting, split for real-time use (see gi_build_live) ----
	gi_build_live( bake, result.live, &lightGrid, relight, exposure, intensity, rays, groupScale );

	// ---- 3. back to lightmap bytes ----
	result.lightmaps.assign( outBytes, 0 );
	byte *out = result.lightmaps.data();
	for ( size_t pix = 0; pix < bake.owner.size(); pix++ ) {
		float rgb[3] = { bake.light[pix * 3], bake.light[pix * 3 + 1], bake.light[pix * 3 + 2] };
		gi_shoulder( rgb );
		out[pix * 3 + 0] = (byte)Com_Clampi( 0, 255, (int)( rgb[0] + 0.5f ) );
		out[pix * 3 + 1] = (byte)Com_Clampi( 0, 255, (int)( rgb[1] + 0.5f ) );
		out[pix * 3 + 2] = (byte)Com_Clampi( 0, 255, (int)( rgb[2] + 0.5f ) );
	}

	// pages no surface uses (deluxemaps: light directions) are simply enlarged
	{
		std::vector<char> used( numPages, 0 );
		for ( const giSurf &s : bake.scene.surfs )
			for ( int k = 0; k < MAXLIGHTMAPS; k++ )
				if ( s.lightmapNum[k] >= 0 && s.lightmapNum[k] < numPages )
					used[s.lightmapNum[k]] = 1;
		for ( int p = 0; p < numPages; p++ ) {
			if ( used[p] )
				continue;
			for ( int y = 0; y < pageSize; y++ ) {
				for ( int x = 0; x < pageSize; x++ ) {
					float c[3];
					gi_sample_bsp_page( srcLightmaps, p, ( x + 0.5f ) / scale - 0.5f, ( y + 0.5f ) / scale - 0.5f, c );
					byte *o = out + ( ( (size_t)p * pageSize + y ) * pageSize + x ) * 3;
					o[0] = (byte)( c[0] + 0.5f ); o[1] = (byte)( c[1] + 0.5f ); o[2] = (byte)( c[2] + 0.5f );
				}
			}
		}
	}

	DG_GpuEnd();
	gi_gpuActive = false;
	delete bakePtr;
	gi_lmSize = DEVOGI_BSP_LM_SIZE;

	gi_progress_end();
	dg_print( "DevoGI: baked %s in %.1fs\n", mapName, ( dg_ms() - startTime ) / 1000.0f );
	result.pageSize = pageSize;
	result.vertexColors.swap( gi_vertexColors );
	result.vertexLamps.swap( gi_vertexLamps );
	return true;
}

/*
===========================================================================
DevoLights: finding the map's own light sources

q3map2 bakes these into the lightmaps and then throws them away. We find
them again, the way q3map2 found them in the first place:

  - Surface lights: shaders with q3map_surfacelight. Every surface using
    one is cut into patches of q3map_lightsubdivide units; each patch
    becomes a glowing light with q3map2's strength formula
    (surfacelight * area * 0.25).
  - Glowing lamps without q3map_surfacelight: many JA lamp textures have a
    bright "glow" (or additive) stage but were lit by light entities that
    the compiler removed. We treat the glowing stage as the light source.
  - The sun: direction, colour and strength from the sky shader's
    q3map_sun / q3map_sunExt line.
  - "light" entities still in the BSP.

The exact strengths don't matter too much: the bake calibrates every lamp
type against the original lightmap anyway.
===========================================================================
*/

struct giLightShader {
	float	value;		// q3map_surfacelight (or the inferred glow strength)
	bool	declared = false;	// the shader says how bright it is (q3map_surfacelight)
	float	subdivide;	// q3map_lightsubdivide: patch size in game units
	gvec3	color;
	bool	unlit;		// no lightmap and no vertex light: it shows its texture as it is
	char	texture[MAX_QPATH];	// its main texture
	// a glowing stage: its mask picture, its colour on top, how often the stage repeats
	// it, and whether it moves over the surface (then no spot of it is always lit)
	char	mask[MAX_QPATH];
	gvec3	maskTint;
	float	maskScale[2];
	bool	maskMoves;
	bool	fixedStrength;		// a tiny glow, see gi_calibrate
};

// average colour of an image (brightest channel = 1), and optionally its average brightness 0..1
static bool gi_image_color( const char *name, gvec3 &out, float *brightness = NULL ) {
	char texName[MAX_QPATH];
	Q_strncpyz( texName, name, sizeof( texName ) );
	COM_StripExtension( texName, texName, sizeof( texName ) );
	byte *pic = NULL;
	int w = 0, h = 0;
	dg_load_image( texName, &pic, &w, &h );
	if ( !pic || w <= 0 || h <= 0 ) {
		if ( pic )
			dg_free_image( pic );
		return false;
	}
	double r = 0, g = 0, b = 0;
	const int step = ( w * h > 65536 ) ? 4 : 1;
	int n = 0;
	for ( int i = 0; i < w * h; i += step, n++ ) {
		r += pic[i * 4 + 0];
		g += pic[i * 4 + 1];
		b += pic[i * 4 + 2];
	}
	dg_free_image( pic );
	const float m = (float)Q_max( r, Q_max( g, b ) );
	if ( m <= 0 )
		return false;
	out = gvec3( (float)( r / m ), (float)( g / m ), (float)( b / m ) );
	if ( brightness )
		*brightness = (float)( m / ( n * 255.0 ) );
	return true;
}

/*
Glow masks. A glowing stage's picture is mostly black, with the parts that glow drawn
in: a door's two green triangles, a row of diodes on a console. The light has to come
from those parts, not evenly from the whole door. So the lit pixels are sorted into
spots (lit pixels that touch), and every surface using the mask gets its lights where
the spots are, in their colours and sizes (see DG_ExtractLights).
*/
#define DG_MASK_SIZE		128		// masks are shrunk to at most this many pixels a side
#define DG_MASK_LIT			0.2f	// lit: at least this share of the mask's brightest pixel
#define DG_MASK_FULL		0.6f	// more of it lit than this: simply the whole surface glows

struct giGlowMask {
	int					w = 0, h = 0;
	std::vector<gvec3>	rgb;	// light per pixel, 0..1
	std::vector<int>	spot;	// which spot a pixel belongs to, -1: dark
};

// false: no usable spots (no picture, or nearly all of it is lit)
static bool gi_load_glow_mask( const char *name, const gvec3 &tint, giGlowMask &mask ) {
	char texName[MAX_QPATH];
	Q_strncpyz( texName, name, sizeof( texName ) );
	COM_StripExtension( texName, texName, sizeof( texName ) );
	byte *pic = NULL;
	int w = 0, h = 0;
	dg_load_image( texName, &pic, &w, &h );
	if ( !pic || w <= 0 || h <= 0 ) {
		if ( pic )
			dg_free_image( pic );
		return false;
	}
	// shrink by averaging, so thin lines and single pixels keep their light
	mask.w = Q_min( w, DG_MASK_SIZE );
	mask.h = Q_min( h, DG_MASK_SIZE );
	mask.rgb.assign( (size_t)mask.w * mask.h, gvec3() );
	double total = 0;
	float peak = 0;
	auto level = []( const gvec3 &c ) { return Q_max( c.x, Q_max( c.y, c.z ) ); };
	for ( int y = 0; y < mask.h; y++ ) {
		const int y0 = y * h / mask.h, y1 = ( y + 1 ) * h / mask.h;
		for ( int x = 0; x < mask.w; x++ ) {
			const int x0 = x * w / mask.w, x1 = ( x + 1 ) * w / mask.w;
			gvec3 sum;
			for ( int j = y0; j < y1; j++ )
				for ( int i = x0; i < x1; i++ ) {
					const byte *c = pic + ( (size_t)j * w + i ) * 4;
					sum += gvec3( c[0], c[1], c[2] );
				}
			sum = sum * ( 1.0f / ( 255.0f * ( y1 - y0 ) * ( x1 - x0 ) ) );
			const gvec3 c( sum.x * tint.x, sum.y * tint.y, sum.z * tint.z );
			mask.rgb[(size_t)y * mask.w + x] = c;
			total += level( c );
			peak = Q_max( peak, level( c ) );
		}
	}
	dg_free_image( pic );
	if ( peak <= 0 )
		return false;

	// the spots: flood fill over the lit pixels, corners count as touching
	const int n = mask.w * mask.h;
	const float lit = peak * DG_MASK_LIT;
	mask.spot.assign( n, -1 );
	std::vector<int> stack;
	int spots = 0, litPixels = 0;
	double litTotal = 0;
	for ( int start = 0; start < n; start++ ) {
		if ( mask.spot[start] >= 0 || level( mask.rgb[start] ) < lit )
			continue;
		mask.spot[start] = spots;
		stack.push_back( start );
		while ( !stack.empty() ) {
			const int at = stack.back();
			stack.pop_back();
			litPixels++;
			litTotal += level( mask.rgb[at] );
			for ( int dy = -1; dy <= 1; dy++ )
				for ( int dx = -1; dx <= 1; dx++ ) {
					const int x = at % mask.w + dx, y = at / mask.w + dy;
					if ( x < 0 || y < 0 || x >= mask.w || y >= mask.h )
						continue;
					const int next = y * mask.w + x;
					if ( mask.spot[next] < 0 && level( mask.rgb[next] ) >= lit ) {
						mask.spot[next] = spots;
						stack.push_back( next );
					}
				}
		}
		spots++;
	}
	if ( litPixels > n * DG_MASK_FULL )
		return false;
	// the soft halo around the spots is light too: the spots give it along with their own
	const float share = (float)( total / litTotal );
	for ( gvec3 &c : mask.rgb )
		c = c * share;
	return true;
}

// reads a shader: does it emit light, how strongly, in which colour?
static bool gi_parse_light_shader( const char *shaderName, giLightShader &ls ) {
	ls.value = 0;
	ls.subdivide = 120.0f;	// q3map2's default
	ls.color = gvec3( 1, 1, 1 );
	ls.unlit = false;
	ls.texture[0] = 0;
	ls.mask[0] = 0;
	ls.maskTint = gvec3( 1, 1, 1 );
	ls.maskScale[0] = ls.maskScale[1] = 1.0f;
	ls.maskMoves = false;
	ls.fixedStrength = false;
	const char *p = R_DevoGI_FindShaderText( shaderName );
	if ( !p )
		return false;

	char lightImage[MAX_QPATH] = "", editorImage[MAX_QPATH] = "", firstMap[MAX_QPATH] = "";
	bool hasRGB = false;
	float rgb[3] = { 1, 1, 1 };
	int depth = 0;

	// stage by stage: we remember the first glowing stage (a "glow" keyword, or an
	// additive blend that is not a reflection) and whether there is a lightmap stage
	bool hasLightmapStage = false, autosprite = false;
	bool decal = false;				// polygonOffset: a decal sitting on a wall, not a lamp
	bool litStage = false;			// a stage lit by vertex light (rgbGen vertex & co): not self-lit
	bool firstStageBlended = false;	// the first stage blends over something: not a solid lamp face
	int stageIndex = -1;
	char glowMap[MAX_QPATH] = "";
	bool glowKeyword = false;
	gvec3 glowTint( 1, 1, 1 );		// the glowing stage's own colour (rgbGen const), on top of its texture
	char stMap[MAX_QPATH] = "";
	bool stLightmap = false, stAdditive = false, stGlow = false, stEnv = false;
	gvec3 stTint( 1, 1, 1 );
	float stScale[2] = { 1, 1 };
	bool stMoves = false, stOneShot = false, glowOneShot = false;
	auto endStage = [&]() {
		if ( stLightmap )
			hasLightmapStage = true;
		// (a stage marked "glow" is the glow mask, whatever additive layers come before it)
		else if ( stMap[0] && !stEnv && ( stGlow || stAdditive ) && ( !glowMap[0] || ( stGlow && !glowKeyword ) ) ) {
			Q_strncpyz( glowMap, stMap, sizeof( glowMap ) );
			glowKeyword = stGlow;
			glowTint = stTint;
			glowOneShot = stOneShot;
			ls.maskScale[0] = stScale[0];
			ls.maskScale[1] = stScale[1];
			ls.maskMoves = stMoves;
		}
	};
	auto rememberMap = [&]( const char *name ) {
		Q_strncpyz( stMap, name, sizeof( stMap ) );
		if ( !firstMap[0] )
			Q_strncpyz( firstMap, name, sizeof( firstMap ) );
	};

	while ( 1 ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( token[0] == '{' ) {
			depth++;
			if ( depth == 2 ) {	// a new stage starts
				stageIndex++;
				stMap[0] = 0;
				stLightmap = stAdditive = stGlow = stEnv = false;
				stTint = gvec3( 1, 1, 1 );
				stScale[0] = stScale[1] = 1.0f;
				stMoves = stOneShot = false;
			}
			continue;
		}
		if ( token[0] == '}' ) {
			if ( depth == 2 )
				endStage();
			if ( --depth <= 0 )
				break;
			continue;
		}
		if ( depth == 2 ) {
			if ( !Q_stricmp( token, "map" ) || !Q_stricmp( token, "clampmap" ) ) {
				token = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( token, "$lightmap" ) )
					stLightmap = true;
				else if ( token[0] && token[0] != '$' && token[0] != '*' )
					rememberMap( token );
			}
			else if ( !Q_stricmp( token, "animmap" ) || !Q_stricmp( token, "clampanimmap" ) ) {
				COM_ParseExt( &p, qfalse );	// frame rate
				token = COM_ParseExt( &p, qfalse );
				if ( token[0] && token[0] != '$' )
					rememberMap( token );
			}
			else if ( !Q_stricmp( token, "oneshotanimmap" ) ) {
				// plays once and stays on its last picture (a door's red light turning
				// green): that one is what the map shows
				COM_ParseExt( &p, qfalse );	// frame rate
				char last[MAX_QPATH] = "";
				while ( 1 ) {
					token = COM_ParseExt( &p, qfalse );
					if ( !token[0] )
						break;
					Q_strncpyz( last, token, sizeof( last ) );
				}
				if ( last[0] && last[0] != '$' ) {
					rememberMap( last );
					stOneShot = true;
				}
			}
			else if ( !Q_stricmp( token, "tcmod" ) ) {
				const char *t = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( t, "scale" ) ) {
					for ( int i = 0; i < 2; i++ )
						stScale[i] *= (float)atof( COM_ParseExt( &p, qfalse ) );
				} else
					stMoves = true;	// scrolls, turns, stretches...
			}
			else if ( !Q_stricmp( token, "glow" ) )
				stGlow = true;
			else if ( !Q_stricmp( token, "blendfunc" ) ) {
				char a[64], b[64] = "";
				Q_strncpyz( a, COM_ParseExt( &p, qfalse ), sizeof( a ) );
				if ( Q_stricmp( a, "add" ) && Q_stricmp( a, "filter" ) && Q_stricmp( a, "blend" ) )
					Q_strncpyz( b, COM_ParseExt( &p, qfalse ), sizeof( b ) );
				if ( !Q_stricmp( a, "add" ) || ( !Q_stricmp( b, "GL_ONE" ) && ( !Q_stricmp( a, "GL_ONE" ) || !Q_stricmp( a, "GL_SRC_ALPHA" ) ) ) )
					stAdditive = true;
				if ( stageIndex == 0 )
					firstStageBlended = true;
			}
			else if ( !Q_stricmp( token, "rgbgen" ) ) {
				const char *g = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmp( g, "vertex" ) || !Q_stricmp( g, "exactvertex" ) || !Q_stricmp( g, "lightingdiffuse" )
					|| !Q_stricmp( g, "oneminusvertex" ) || !Q_stricmp( g, "lightingdiffuseentity" ) )
					litStage = true;
				else if ( !Q_stricmp( g, "const" ) || !Q_stricmp( g, "constant" ) ) {
					// rgbGen const ( r g b ): the stage is tinted this colour
					float c3[3] = { 1, 1, 1 };
					int n = 0;
					while ( n < 3 ) {
						const char *t = COM_ParseExt( &p, qfalse );
						if ( !t[0] )
							break;
						if ( t[0] == '(' || t[0] == ')' )
							continue;
						c3[n++] = (float)atof( t );
					}
					stTint = gvec3( c3[0], c3[1], c3[2] );
				}
			}
			else if ( !Q_stricmp( token, "tcgen" ) ) {
				if ( !Q_stricmp( COM_ParseExt( &p, qfalse ), "environment" ) )
					stEnv = true;	// a shiny reflection layer, not light
			}
			continue;
		}
		if ( depth == 1 ) {
			if ( !Q_stricmp( token, "polygonoffset" ) ) {
				decal = true;
				continue;
			}
			if ( !Q_stricmp( token, "deformvertexes" ) || !Q_stricmp( token, "deform" ) ) {
				const char *t = COM_ParseExt( &p, qfalse );
				if ( !Q_stricmpn( t, "autosprite", 10 ) || !Q_stricmp( t, "flare" ) )
					autosprite = true;	// coronas and flare sprites are glare, not light
				continue;
			}
			if ( !Q_stricmp( token, "q3map_surfacelight" ) || !Q_stricmp( token, "surfacelight" ) ) {
				ls.value = atof( COM_ParseExt( &p, qfalse ) );
				ls.declared = ls.value > 0;
			}
			else if ( !Q_stricmp( token, "q3map_lightsubdivide" ) )
				ls.subdivide = atof( COM_ParseExt( &p, qfalse ) );
			else if ( !Q_stricmp( token, "q3map_lightRGB" ) ) {
				for ( int i = 0; i < 3; i++ )
					rgb[i] = atof( COM_ParseExt( &p, qfalse ) );
				hasRGB = true;
			}
			else if ( !Q_stricmp( token, "q3map_lightimage" ) )
				Q_strncpyz( lightImage, COM_ParseExt( &p, qfalse ), sizeof( lightImage ) );
			else if ( !Q_stricmp( token, "qer_editorimage" ) )
				Q_strncpyz( editorImage, COM_ParseExt( &p, qfalse ), sizeof( editorImage ) );
		}
	}

	/*
	No q3map_surfacelight, but the shader clearly glows - Raven lit those places with
	light entities that the compiler removed, so we bring the light back:
	  - a glowing stage: an explicit "glow" stage, or an additive (light-adding) stage
	    that isn't a reflection, on any surface (lamp textures and lamp models)
	  - a fullbright lamp face: no lightmap and no vertex lighting at all, a solid first
	    stage, and a bright texture (e.g. plain white ceiling light panels)
	Decals (polygonOffset) and flare sprites are left out. Glow textures are mostly
	black, so their average brightness tells how much of the surface really glows.
	The strength is only a starting point: calibration matches every lamp type to the
	original map afterwards, and can switch a false lamp off completely.
	*/
	if ( ls.value <= 0 && !autosprite && !decal && g_set.glow > 0 ) {
		float brightness = 0;
		gvec3 c;
		// (a mask marked "glow" always counts, however little of it is lit; an additive
		// layer that is nearly black is more likely dirt or shine than light)
		if ( glowMap[0] && gi_image_color( glowMap, c, &brightness ) && ( glowKeyword || brightness > 0.01f ) ) {
			// the glow's colour is its texture's, tinted by the stage's own colour if it has one
			const gvec3 tinted( c.x * glowTint.x, c.y * glowTint.y, c.z * glowTint.z );
			const float m = Q_max( tinted.x, Q_max( tinted.y, tinted.z ) );
			const float cm = Q_max( c.x, Q_max( c.y, c.z ) );
			if ( m <= 1e-4f || cm <= 1e-4f )
				return false;
			ls.value = g_set.glow * brightness * ( m / cm );
			ls.subdivide = 32.0f;	// small fixtures: small patches
			ls.color = tinted * ( 1.0f / m );
			// a stage that draws the lamp glowing says the lamp is on: like q3map_surfacelight,
			// matching the original may make it brighter, never dimmer than the shared strength
			// (the original's dim hand-placed lights left wall lamps lighting almost nothing)
			ls.declared = true;
			Q_strncpyz( ls.mask, glowMap, sizeof( ls.mask ) );
			ls.maskTint = glowTint;
			ls.fixedStrength = glowKeyword && ( brightness <= 0.01f || glowOneShot );
			return true;
		}
		/*
		An unlit surface - no lightmap and no vertex light, so it shows its texture as it
		is - is treated as a light: a fake sky cube, a lamp the designers simply left
		unlit so it pops out. The lighter the texture, the brighter. (Very dark ones are
		left alone.) Small ones become lamps with soft shadows; big ones glow through
		the bounce light instead (see DG_ExtractLights).
		*/
		if ( !hasLightmapStage && !litStage && !firstStageBlended && firstMap[0]
			&& gi_image_color( firstMap, c, &brightness ) && brightness > 0.05f ) {
			ls.value = g_set.glow * brightness;
			ls.subdivide = 32.0f;
			ls.color = c;
			ls.unlit = true;
			Q_strncpyz( ls.texture, firstMap, sizeof( ls.texture ) );
			return true;
		}
	}
	if ( !firstMap[0] && glowMap[0] )
		Q_strncpyz( firstMap, glowMap, sizeof( firstMap ) );
	if ( ls.value <= 0 )
		return false;
	if ( ls.subdivide < 8.0f )
		ls.subdivide = 8.0f;

	// the light's colour, picked like q3map2 does: lightRGB, else the light image,
	// editor image, first stage texture, or the shader name as a texture
	if ( hasRGB ) {
		const float m = Q_max( rgb[0], Q_max( rgb[1], rgb[2] ) );
		if ( m > 0 )
			ls.color = gvec3( rgb[0] / m, rgb[1] / m, rgb[2] / m );
	} else {
		const char *candidates[4] = { lightImage, editorImage, firstMap, shaderName };
		for ( const char *c : candidates ) {
			if ( c[0] && gi_image_color( c, ls.color ) )
				break;
		}
	}
	return true;
}

// the sun of a sky shader: q3map_sun / q3map_sunExt / sun  r g b intensity azimuth elevation
static bool gi_parse_sun( const char *shaderName, gvec3 &color, float &intensity, gvec3 &dir ) {
	const char *p = R_DevoGI_FindShaderText( shaderName );
	if ( !p )
		return false;
	int depth = 0;
	while ( 1 ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			return false;
		if ( token[0] == '{' ) { depth++; continue; }
		if ( token[0] == '}' ) { if ( --depth <= 0 ) return false; continue; }
		if ( depth == 1 && ( !Q_stricmp( token, "q3map_sun" ) || !Q_stricmp( token, "q3map_sunExt" ) || !Q_stricmp( token, "sun" )
			|| !Q_stricmp( token, "q3gl2_sun" ) ) ) {
			float c[3];
			for ( int i = 0; i < 3; i++ )
				c[i] = atof( COM_ParseExt( &p, qfalse ) );
			intensity = atof( COM_ParseExt( &p, qfalse ) );
			const float az = DEG2RAD( atof( COM_ParseExt( &p, qfalse ) ) );
			const float el = DEG2RAD( atof( COM_ParseExt( &p, qfalse ) ) );
			const float m = Q_max( c[0], Q_max( c[1], c[2] ) );
			color = m > 0 ? gvec3( c[0] / m, c[1] / m, c[2] / m ) : gvec3( 1, 1, 1 );
			dir = gnorm( gvec3( cosf( az ) * cosf( el ), sinf( az ) * cosf( el ), sinf( el ) ) );
			return intensity > 0;
		}
	}
}

/*
A sky without a sun line (q3map_sun) often still has a sun painted into its sky box:
a small, burnt-out white disc. Clouds can be just as bright, but are rarely pure
white and never that small. So: take the purest white of the six faces (all three
channels at the top of the range, loosening step by step if none is), find where most
of it gathers, and accept it as the sun only if nearly all of it sits in one small
spot above the horizon. That spot's middle is the sun's direction, its colour the
sun's colour. The strength is a typical q3map_sun value; the calibration matches it
to the map's original lighting anyway.
*/
static bool gi_sky_find_sun( const char *shaderName, gvec3 &color, gvec3 &dir ) {
	const char *p = R_DevoGI_FindShaderText( shaderName );
	char farbox[MAX_QPATH] = "";
	int depth = 0;
	while ( p ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( token[0] == '{' ) { depth++; continue; }
		if ( token[0] == '}' ) { if ( --depth <= 0 ) break; continue; }
		if ( depth == 1 && !Q_stricmp( token, "skyparms" ) ) {
			token = COM_ParseExt( &p, qfalse );
			if ( token[0] && token[0] != '-' )
				Q_strncpyz( farbox, token, sizeof( farbox ) );
		}
	}
	if ( !farbox[0] )
		return false;

	struct hotPixel { gvec3 d, c; float w; byte white; };
	std::vector<hotPixel> hot;
	static const char *suffix[6] = { "rt", "bk", "lf", "ft", "up", "dn" };
	for ( int f = 0; f < 6; f++ ) {
		char name[MAX_QPATH];
		Com_sprintf( name, sizeof( name ), "%s_%s", farbox, suffix[f] );
		byte *pic = NULL;
		int w = 0, h = 0;
		dg_load_image( name, &pic, &w, &h );
		if ( !pic || w <= 0 || h <= 0 ) {
			if ( pic )
				dg_free_image( pic );
			return false;
		}
		for ( int y = 0; y < h; y++ ) {
			for ( int x = 0; x < w; x++ ) {
				const byte *px = &pic[( (size_t)y * w + x ) * 4];
				const byte white = Q_min( px[0], Q_min( px[1], px[2] ) );
				if ( white < 240 )
					continue;
				// the direction of this pixel (the inverse of gi_sky_radiance's mapping)
				const float s = ( x + 0.5f ) / w * 2.0f - 1.0f, t = 1.0f - ( y + 0.5f ) / h * 2.0f;
				gvec3 d;
				switch ( f ) {
					case 0: d = gvec3( 1, -s, t ); break;
					case 1: d = gvec3( -1, s, t ); break;
					case 2: d = gvec3( s, 1, t ); break;
					case 3: d = gvec3( -s, -1, t ); break;
					case 4: d = gvec3( -t, -s, 1 ); break;
					default: d = gvec3( t, -s, -1 ); break;
				}
				// the piece of sky this pixel covers (smaller towards a face's corners)
				const float r2 = 1.0f + s * s + t * t;
				hotPixel hp;
				hp.d = gnorm( d );
				hp.c = gvec3( px[0] / 255.0f, px[1] / 255.0f, px[2] / 255.0f );
				hp.w = 4.0f / ( (float)w * h ) / ( r2 * sqrtf( r2 ) );
				hp.white = white;
				hot.push_back( hp );
			}
		}
		dg_free_image( pic );
	}

	const float spot = cosf( DEG2RAD( 6.0f ) );		// how far around its middle a sun disc reaches
	for ( int level = 255; level >= 240; level -= 5 ) {
		float total = 0;
		gvec3 seed;
		float seedWeight = 0;
		// the densest bit of white: a few candidates, each counted over its spot
		std::vector<const hotPixel *> set;
		for ( const hotPixel &hp : hot )
			if ( hp.white >= level ) {
				set.push_back( &hp );
				total += hp.w;
			}
		if ( set.empty() )
			continue;
		const size_t step = Q_max( (size_t)1, set.size() / 256 );
		for ( size_t i = 0; i < set.size(); i += step ) {
			float sum = 0;
			for ( const hotPixel *q : set )
				if ( gdot( set[i]->d, q->d ) >= spot )
					sum += q->w;
			if ( sum > seedWeight ) {
				seedWeight = sum;
				seed = set[i]->d;
			}
		}
		// settle on the middle of that spot
		gvec3 mid = seed, col;
		float inSpot = 0;
		for ( int it = 0; it < 4; it++ ) {
			gvec3 sum;
			col = gvec3();
			inSpot = 0;
			for ( const hotPixel *q : set )
				if ( gdot( mid, q->d ) >= spot ) {
					sum += q->d * q->w;
					col += q->c * q->w;
					inSpot += q->w;
				}
			if ( inSpot <= 0 )
				break;
			mid = gnorm( sum );
		}
		// most of the white must be in the spot, and the spot must not be a whole cloud bank
		if ( inSpot <= 0 || inSpot < 0.6f * total || inSpot > 0.03f || mid.z < 0.05f ) {
			if ( set.size() > 64 )
				return false;		// lots of scattered white: clouds, not a sun
			continue;
		}
		dir = mid;
		color = col * ( 1.0f / inSpot );
		const float m = Q_max( color.x, Q_max( color.y, color.z ) );
		color = m > 0 ? color * ( 1.0f / m ) : gvec3( 1, 1, 1 );
		dg_print( "DevoGI: %s has no sun line; found the sun in its sky box (%s): elevation %.0f degrees\n",
			shaderName, farbox, asinf( Com_Clamp( -1.0f, 1.0f, dir.z ) ) * 57.2957795f );
		return true;
	}
	return false;
}

/*
===========================================================================
Lamp models: the glowing models the game places on the map (misc_model_static).
They are not in the BSP - cgame draws them - so the map's light sources never had
them: a wall lamp model glowed and lit nothing. Here they are read like cgame places
them (their md3, frame 0, turned by the entity's angles, scaled by its modelscale and
moved to its origin), and the surfaces whose shader glows become lamps like the map's
own glowing surfaces: baked, live, calibrated against the original map.
===========================================================================
*/
struct giModelTri {
	gvec3	v0, e1, e2, n;
	int		key;		// which model surface (instance * 256 + surface)
	int		shader;		// index into the lamp models' shaders
};

// AnglesToAxis: forward, left, up from pitch, yaw, roll in degrees
static void gi_angles_axis( const float angles[3], gvec3 axis[3] ) {
	const float p = DEG2RAD( angles[0] ), y = DEG2RAD( angles[1] ), r = DEG2RAD( angles[2] );
	const float sp = sinf( p ), cp = cosf( p ), sy = sinf( y ), cy = cosf( y ), sr = sinf( r ), cr = cosf( r );
	axis[0] = gvec3( cp * cy, cp * sy, -sp );
	const gvec3 right( -sr * sp * cy + cr * sy, -sr * sp * sy - cr * cy, -sr * cp );
	axis[1] = right * -1.0f;
	axis[2] = gvec3( cr * sp * cy + sr * sy, cr * sp * sy - sr * cy, cr * cp );
}

static void gi_model_lamps( const byte *fileBase, const dheader_t *header, std::vector<std::string> &shaderNames,
	std::vector<giLightShader> &shaders, std::vector<giModelTri> &tris ) {
	if ( !g_host || !g_host->readFile || !g_host->freeFile )
		return;
	const lump_t &le = header->lumps[LUMP_ENTITIES];
	if ( le.filelen <= 0 )
		return;
	std::vector<char> text( (const char *)( fileBase + le.fileofs ), (const char *)( fileBase + le.fileofs ) + le.filelen );
	text.push_back( 0 );
	const char *p = text.data();

	struct surf_t { std::string shader; std::vector<gvec3> xyz, normal; std::vector<int> idx; };
	std::map<std::string, std::vector<surf_t>> models;		// md3 name -> its surfaces (frame 0)
	std::map<std::string, int> slotOf;						// shader name -> lamp shader slot, -1 = not a lamp
	int instance = 0, placed = 0;

	auto load = [&]( const std::string &name ) -> const std::vector<surf_t> & {
		auto found = models.find( name );
		if ( found != models.end() )
			return found->second;
		std::vector<surf_t> &out = models[name];
		uint8_t *data = NULL;
		const int len = g_host->readFile( name.c_str(), &data );
		if ( len < 108 || !data ) {
			if ( data )
				g_host->freeFile( data );
			return out;
		}
		auto i32 = [&]( int at ) { int v; memcpy( &v, data + at, 4 ); return LittleLong( v ); };
		if ( memcmp( data, "IDP3", 4 ) == 0 ) {
			const int numSurfaces = i32( 84 ), ofsSurfaces = i32( 100 );
			int at = ofsSurfaces;
			for ( int s = 0; s < numSurfaces && at > 0 && at + 108 <= len; s++ ) {
				const int numShaders = i32( at + 76 ), numVerts = i32( at + 80 ), numTris = i32( at + 84 );
				const int ofsTris = i32( at + 88 ), ofsShaders = i32( at + 92 ), ofsXyz = i32( at + 100 ), ofsEnd = i32( at + 104 );
				if ( numVerts <= 0 || numTris <= 0 || ofsEnd <= 0 || at + ofsEnd > len
					|| at + ofsTris + numTris * 12 > len || at + ofsXyz + numVerts * 8 > len ) {
					break;
				}
				surf_t sf;
				char shader[MAX_QPATH] = "";
				if ( numShaders > 0 && at + ofsShaders + 64 <= len ) {
					memcpy( shader, data + at + ofsShaders, 64 );
					shader[MAX_QPATH - 1] = 0;
				}
				COM_StripExtension( shader, shader, sizeof( shader ) );
				sf.shader = shader;
				for ( int v = 0; v < numVerts; v++ ) {
					short xyzn[4];
					memcpy( xyzn, data + at + ofsXyz + v * 8, 8 );
					sf.xyz.push_back( gvec3( (float)xyzn[0], (float)xyzn[1], (float)xyzn[2] ) * ( 1.0f / 64.0f ) );
					// the packed normal: latitude and longitude, 0..255 each
					const int packed = (unsigned short)xyzn[3];
					const float lat = ( ( packed >> 8 ) & 255 ) * ( 2.0f * 3.14159265f / 255.0f );
					const float lng = ( packed & 255 ) * ( 2.0f * 3.14159265f / 255.0f );
					sf.normal.push_back( gvec3( cosf( lat ) * sinf( lng ), sinf( lat ) * sinf( lng ), cosf( lng ) ) );
				}
				for ( int k = 0; k < numTris * 3; k++ ) {
					const int vi = i32( at + ofsTris + k * 4 );
					sf.idx.push_back( vi >= 0 && vi < numVerts ? vi : 0 );
				}
				out.push_back( sf );
				at += ofsEnd;
			}
		}
		g_host->freeFile( data );
		return out;
	};

	while ( 1 ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( token[0] != '{' )
			continue;
		char classname[MAX_QPATH] = "", model[MAX_QPATH] = "";
		float origin[3] = { 0, 0, 0 }, angles[3] = { 0, 0, 0 }, scale[3] = { 1, 1, 1 };
		while ( 1 ) {
			char key[MAX_KEY];
			token = COM_ParseExt( &p, qtrue );
			if ( !token[0] || token[0] == '}' )
				break;
			Q_strncpyz( key, token, sizeof( key ) );
			token = COM_ParseExt( &p, qtrue );
			if ( !token[0] )
				break;
			if ( !Q_stricmp( key, "classname" ) )
				Q_strncpyz( classname, token, sizeof( classname ) );
			else if ( !Q_stricmp( key, "model" ) )
				Q_strncpyz( model, token, sizeof( model ) );
			else if ( !Q_stricmp( key, "origin" ) )
				sscanf( token, "%f %f %f", &origin[0], &origin[1], &origin[2] );
			else if ( !Q_stricmp( key, "angles" ) )
				sscanf( token, "%f %f %f", &angles[0], &angles[1], &angles[2] );
			else if ( !Q_stricmp( key, "angle" ) )
				angles[1] = atof( token );
			else if ( !Q_stricmp( key, "modelscale" ) )
				scale[0] = scale[1] = scale[2] = atof( token );
			else if ( !Q_stricmp( key, "modelscale_vec" ) )
				sscanf( token, "%f %f %f", &scale[0], &scale[1], &scale[2] );
		}
		const size_t ml = strlen( model );
		if ( Q_stricmp( classname, "misc_model_static" ) || ml < 4 || Q_stricmp( model + ml - 4, ".md3" ) )
			continue;
		const std::vector<surf_t> &surfs = load( model );
		gvec3 axis[3];
		gi_angles_axis( angles, axis );
		const gvec3 org( origin[0], origin[1], origin[2] );
		bool lamp = false;
		for ( size_t s = 0; s < surfs.size(); s++ ) {
			const surf_t &sf = surfs[s];
			auto it = slotOf.find( sf.shader );
			int slot;
			if ( it == slotOf.end() ) {
				giLightShader ls;
				slot = -1;
				if ( !sf.shader.empty() && gi_parse_light_shader( sf.shader.c_str(), ls ) && !ls.unlit ) {
					// models are dense and often large: coarser patches keep the lamp count sane
					ls.subdivide = Q_max( ls.subdivide, 64.0f );
					slot = (int)shaders.size();
					shaders.push_back( ls );
					shaderNames.push_back( sf.shader );
				}
				slotOf[sf.shader] = slot;
			} else {
				slot = it->second;
			}
			if ( slot < 0 )
				continue;
			lamp = true;
			auto place = [&]( const gvec3 &v ) {
				return org + axis[0] * ( v.x * scale[0] ) + axis[1] * ( v.y * scale[1] ) + axis[2] * ( v.z * scale[2] );
			};
			for ( size_t k = 0; k + 2 < sf.idx.size(); k += 3 ) {
				const int a = sf.idx[k], b = sf.idx[k + 1], c = sf.idx[k + 2];
				giModelTri mt;
				mt.v0 = place( sf.xyz[a] );
				mt.e1 = place( sf.xyz[b] ) - mt.v0;
				mt.e2 = place( sf.xyz[c] ) - mt.v0;
				const gvec3 cr = gcross( mt.e1, mt.e2 );
				if ( gdot( cr, cr ) < 1e-6f )
					continue;
				mt.n = gnorm( cr );
				// facing the way the model's own normals say (the winding may be either way)
				const gvec3 vn = sf.normal[a] + sf.normal[b] + sf.normal[c];
				const gvec3 wn = axis[0] * vn.x + axis[1] * vn.y + axis[2] * vn.z;
				if ( gdot( mt.n, wn ) < 0 )
					mt.n = mt.n * -1.0f;
				mt.key = instance * 256 + (int)( s & 255 );
				mt.shader = slot;
				tris.push_back( mt );
			}
		}
		instance++;
		placed += lamp ? 1 : 0;
	}
	if ( placed )
		dg_print( "DevoLights: %d lamp models on the map glow with %d shaders\n", placed, (int)shaders.size() );
}

/*
Fires that share a room share its light.

Every fire has the same strength (see DG_ExtractLights and gi_calibrate), right for a room
with a few of them: mp/ffa2 has 28 on the whole map, about four to a hall. kor1 has 292,
typically sixteen to a hall and up to forty - their light added up and drowned every room in
orange. So each fire counts the fires that share its room, itself included. Up to
DG_FIRES_FULL keep their full strength; with more, each gets DG_FIRES_FULL / count of it, so
the room as a whole is never lit by more than about DG_FIRES_FULL fires' worth.

In the same room: the map's own visibility table says one can be seen from where the other
is (a map without the table: distance alone). A fire within DG_FIRES_NEAR units counts fully
and less and less up to DG_FIRES_FAR, so strengths change gradually along a long hall.

Only the map file goes into it, so the game and the compiler get the same strengths. The
lumps are read as plain numbers (plane: normal, distance; node: plane, two children, box;
leaf: cluster first), as this file is shared by two programs with their own map headers.
*/
#define DG_FIRES_FULL	6.0f
#define DG_FIRES_NEAR	512.0f
#define DG_FIRES_FAR	1536.0f

static int gi_map_int( const byte *p )
{
	int v;
	memcpy( &v, p, sizeof( v ) );
	return LittleLong( v );
}

static float gi_map_float( const byte *p )
{
	float v;
	memcpy( &v, p, sizeof( v ) );
	return LittleFloat( v );
}

// the visibility cluster a point lies in, -1 = none (inside a wall) or a broken tree
static int gi_point_cluster( const byte *fileBase, const dheader_t *header, const gvec3 &p )
{
	const lump_t &planes = header->lumps[LUMP_PLANES], &nodes = header->lumps[LUMP_NODES], &leafs = header->lumps[LUMP_LEAFS];
	const int planeSize = 16, nodeSize = 36, leafSize = 48;
	const int numPlanes = planes.filelen / planeSize, numNodes = nodes.filelen / nodeSize, numLeafs = leafs.filelen / leafSize;
	int n = 0;
	for ( int step = 0; n >= 0; step++ ) {
		if ( n >= numNodes || step > numNodes )
			return -1;
		const byte *node = fileBase + nodes.fileofs + (size_t)n * nodeSize;
		const int pl = gi_map_int( node );
		if ( pl < 0 || pl >= numPlanes )
			return -1;
		const byte *plane = fileBase + planes.fileofs + (size_t)pl * planeSize;
		const float side = gi_map_float( plane ) * p.x + gi_map_float( plane + 4 ) * p.y + gi_map_float( plane + 8 ) * p.z
			- gi_map_float( plane + 12 );
		n = gi_map_int( node + ( side >= 0 ? 4 : 8 ) );	// (negative: a leaf, counted from -1 down)
	}
	const int leaf = -n - 1;
	return leaf < numLeafs ? gi_map_int( fileBase + leafs.fileofs + (size_t)leaf * leafSize ) : -1;
}

static void gi_share_fires( const byte *fileBase, const dheader_t *header )
{
	std::vector<int> fires, clusters;
	for ( int i = 0; i < (int)gi_lights.size(); i++ ) {
		if ( gi_lights[i].group == gi_fireGroup ) {
			fires.push_back( i );
			clusters.push_back( gi_point_cluster( fileBase, header, gi_lights[i].origin ) );
		}
	}
	if ( fires.size() <= (size_t)DG_FIRES_FULL )
		return;

	// the visibility table: for every cluster one row of bits, one bit per cluster
	const lump_t &lv = header->lumps[LUMP_VISIBILITY];
	const byte *vis = fileBase + lv.fileofs;
	int numClusters = 0, rowBytes = 0;
	if ( lv.filelen > 8 ) {
		numClusters = gi_map_int( vis );
		rowBytes = gi_map_int( vis + 4 );
		if ( numClusters <= 0 || rowBytes < ( numClusters + 7 ) / 8 || (int64_t)numClusters * rowBytes > lv.filelen - 8 )
			numClusters = 0;	// (not usable: distance alone)
	}

	int lowered = 0;
	float lowest = 1.0f;
	for ( size_t a = 0; a < fires.size(); a++ ) {
		float sharing = 0;
		for ( size_t b = 0; b < fires.size(); b++ ) {
			const int ca = clusters[a], cb = clusters[b];
			if ( ca >= 0 && ca < numClusters && cb >= 0 && cb < numClusters
				&& !( vis[8 + (size_t)ca * rowBytes + ( cb >> 3 )] & ( 1 << ( cb & 7 ) ) ) )
				continue;
			const gvec3 d = gi_lights[fires[a]].origin - gi_lights[fires[b]].origin;
			sharing += Com_Clamp( 0.0f, 1.0f, ( DG_FIRES_FAR - sqrtf( gdot( d, d ) ) ) / ( DG_FIRES_FAR - DG_FIRES_NEAR ) );
		}
		if ( sharing <= DG_FIRES_FULL )
			continue;
		const float share = DG_FIRES_FULL / sharing;
		devoLight_t &lt = gi_lights[fires[a]];
		lt.photons *= share;
		lt.radius = Com_Clamp( 32.0f, 4096.0f, sqrtf( lt.photons ) );	// (it reaches less far, too)
		lowest = Q_min( lowest, share );
		lowered++;
	}
	if ( lowered )
		dg_print( "DevoLights: %d of %d fires lowered, they share a room with many (the most to %d%%)\n",
			lowered, (int)fires.size(), (int)( lowest * 100.0f + 0.5f ) );
}

/*
A glowing effect's light (fx_runner, see DG_ExtractLights). An effect file
(effects/<name>.efx) is a list of particles, each with its textures ("shaders [ ... ]")
and the colour it is tinted with ("rgb { start r g b [r g b] }"). Particles flagged
"useAlpha" are see-through (smoke); the rest add their light - they glow. The light's
colour is the glowing particles' textures' colour times their tint, weighted by how
bright each is: orange for a fire, blue for a plasma glow - from the effect itself, on
any map. False when the effect has no glowing particle (or can't be read).
*/
static bool gi_effect_light_color( const char *fxFile, gvec3 &out ) {
	if ( !g_host || !g_host->readFile || !g_host->freeFile )
		return false;
	char path[MAX_QPATH];
	Q_strncpyz( path, fxFile, sizeof( path ) );
	COM_StripExtension( path, path, sizeof( path ) );
	const std::string name = Q_stricmpn( path, "effects/", 8 ) ? std::string( "effects/" ) + path + ".efx" : std::string( path ) + ".efx";
	uint8_t *data = NULL;
	const int len = g_host->readFile( name.c_str(), &data );
	if ( len <= 0 || !data )
		return false;
	std::vector<char> text( (const char *)data, (const char *)data + len );
	text.push_back( 0 );
	g_host->freeFile( data );

	gvec3 sum;
	float weight = 0;
	const char *p = text.data();
	while ( 1 ) {
		const char *token = COM_ParseExt( &p, qtrue );
		if ( !token[0] )
			break;
		if ( Q_stricmp( token, "Particle" ) && Q_stricmp( token, "OrientedParticle" ) && Q_stricmp( token, "Tail" )
			&& Q_stricmp( token, "Line" ) && Q_stricmp( token, "Light" ) )
			continue;
		token = COM_ParseExt( &p, qtrue );
		if ( token[0] != '{' )
			continue;
		bool useAlpha = false;
		gvec3 tint( 1, 1, 1 );
		std::vector<std::string> shaders;
		int depth = 1;
		while ( depth > 0 ) {
			token = COM_ParseExt( &p, qtrue );
			if ( !token[0] )
				break;
			if ( token[0] == '{' ) { depth++; continue; }
			if ( token[0] == '}' ) { depth--; continue; }
			if ( depth == 1 && !Q_stricmp( token, "flags" ) ) {
				// the rest of the line: the particle's flags
				while ( 1 ) {
					const char *f = COM_ParseExt( &p, qfalse );
					if ( !f[0] )
						break;
					if ( !Q_stricmp( f, "useAlpha" ) )
						useAlpha = true;
				}
			}
			else if ( depth == 1 && !Q_stricmp( token, "rgb" ) ) {
				// rgb { start r g b [r2 g2 b2] ... }: the average of the start range
				token = COM_ParseExt( &p, qtrue );
				if ( token[0] != '{' )
					continue;
				int d2 = 1;
				while ( d2 > 0 ) {
					token = COM_ParseExt( &p, qtrue );
					if ( !token[0] )
						break;
					if ( token[0] == '{' ) { d2++; continue; }
					if ( token[0] == '}' ) { d2--; continue; }
					if ( !Q_stricmp( token, "start" ) ) {
						float v[6];
						int n = 0;
						while ( n < 6 ) {
							const char *f = COM_ParseExt( &p, qfalse );
							if ( !f[0] )
								break;
							v[n++] = (float)atof( f );
						}
						if ( n >= 6 )
							tint = gvec3( ( v[0] + v[3] ) * 0.5f, ( v[1] + v[4] ) * 0.5f, ( v[2] + v[5] ) * 0.5f );
						else if ( n >= 3 )
							tint = gvec3( v[0], v[1], v[2] );
					}
				}
			}
			else if ( depth == 1 && !Q_stricmp( token, "shaders" ) ) {
				token = COM_ParseExt( &p, qtrue );
				if ( token[0] != '[' )
					continue;
				while ( 1 ) {
					token = COM_ParseExt( &p, qtrue );
					if ( !token[0] || token[0] == ']' )
						break;
					shaders.push_back( token );
				}
			}
		}
		if ( useAlpha )
			continue;	// see-through: smoke, dust
		for ( const std::string &sh : shaders ) {
			// the shader's texture, or an image of that name
			char tex[MAX_QPATH];
			gi_shader_texture( sh.c_str(), tex, sizeof( tex ) );
			gvec3 c;
			float brightness = 0;
			if ( !gi_image_color( tex, c, &brightness ) && !gi_image_color( sh.c_str(), c, &brightness ) )
				continue;
			const gvec3 lit( c.x * tint.x, c.y * tint.y, c.z * tint.z );
			const float w = Q_max( 0.0f, brightness ) * Q_max( tint.x, Q_max( tint.y, tint.z ) );
			sum += lit * w;
			weight += w;
		}
	}
	if ( weight <= 1e-4f )
		return false;
	gvec3 c = sum * ( 1.0f / weight );
	const float m = Q_max( c.x, Q_max( c.y, c.z ) );
	if ( m <= 1e-4f )
		return false;
	out = c * ( 1.0f / m );
	return true;
}

void DG_ExtractLights( const char *mapName, const byte *fileBase, const dgSettings &settings )
{
	g_set = settings;
	const dheader_t *header = (const dheader_t *)fileBase;
	gi_lights.clear();
	gi_hasSun = false;
	Q_strncpyz( gi_lightsMap, mapName, sizeof( gi_lightsMap ) );
	gi_lightsHash = 0;
	{
		std::lock_guard<std::mutex> lock( gi_usedImagesLock );
		gi_usedImages.clear();
	}
	if ( !fileBase )
		return;		// no map: no lights (DevoGI is off for it)
	const int startTime = dg_ms();

	// shaders: which ones emit light, and where is the sun?
	const lump_t &l = header->lumps[LUMP_SHADERS];
	const dshader_t *in = (const dshader_t *)( fileBase + l.fileofs );
	const int numShaders = l.filelen / sizeof( dshader_t );
	// the lamp models' glowing shaders come after the map's own (see gi_model_lamps)
	std::vector<std::string> modelShaderNames;
	std::vector<giLightShader> modelShaders;
	std::vector<giModelTri> modelTris;
	// (lamp models give no light, as in the beta 0.0.1 release: gi_model_lamps is not used)
	(void)gi_model_lamps;
	gi_numMapShaders = numShaders;
	const int numAll = numShaders + (int)modelShaders.size();
	std::vector<giLightShader> lightShaders( Q_max( 1, numAll ) );
	std::vector<char> emits( Q_max( 1, numAll ), 0 );
	int numEmitting = 0;

	// calibration groups: one per shader, then light entities, the sun and glowing effects
	gi_entityGroup = Q_max( 1, numAll );
	gi_sunGroup = gi_entityGroup + 1;
	gi_fireGroup = gi_sunGroup + 1;
	gi_numGroups = gi_fireGroup + 1;
	gi_groupNames.assign( gi_numGroups, std::string() );
	for ( int i = 0; i < numShaders; i++ )
		gi_groupNames[i] = in[i].shader;
	for ( size_t k = 0; k < modelShaders.size(); k++ )
		gi_groupNames[numShaders + k] = modelShaderNames[k] + " (lamp model)";
	gi_groupNames[gi_entityGroup] = "light entities";
	gi_groupNames[gi_sunGroup] = "the sun";
	gi_groupNames[gi_fireGroup] = "glowing effects (fx_runner)";

	giScene scene;
	scene.shaders.resize( Q_max( 1, numShaders ) );
	for ( int i = 0; i < numShaders; i++ ) {
		giShader &s = scene.shaders[i];
		s.surfaceFlags = LittleLong( in[i].surfaceFlags );
		s.contentFlags = LittleLong( in[i].contentFlags );
		s.albedo = gvec3( 0.5f, 0.5f, 0.5f );
		if ( s.surfaceFlags & SURF_SKY ) {
			if ( !gi_hasSun && gi_parse_sun( in[i].shader, gi_sunColor, gi_sunIntensity, gi_sunDir ) )
				gi_hasSun = true;
			continue;
		}
		if ( gi_parse_light_shader( in[i].shader, lightShaders[i] ) ) {
			emits[i] = 1;
			numEmitting++;
		}
	}
	if ( !gi_hasSun ) {
		for ( int i = 0; i < numShaders && !gi_hasSun; i++ ) {
			if ( !( scene.shaders[i].surfaceFlags & SURF_SKY ) )
				continue;
			if ( gi_sky_find_sun( in[i].shader, gi_sunColor, gi_sunDir ) ) {
				gi_sunIntensity = 65.0f;
				gi_hasSun = true;
			}
		}
	}

	for ( size_t k = 0; k < modelShaders.size(); k++ ) {
		lightShaders[numShaders + k] = modelShaders[k];
		emits[numShaders + k] = 1;
		numEmitting++;
	}

	// surface lights: cut every emitting surface into patches of the shader's subdivide size
	gi_emitTexture.assign( Q_max( 1, numShaders ), std::string() );
	gi_emitScale.assign( Q_max( 1, numShaders ), 1.0f );
	if ( numEmitting ) {
		gi_build_geometry( scene, fileBase, header );

		// big unlit surfaces (a whole fake sky box, a large glowing panel) would become
		// thousands of little lamps: instead they glow through the bounce light, pixel
		// by pixel, like the real sky does
		{
			std::vector<float> surfArea( scene.surfs.size(), 0.0f );
			for ( const giTri &t : scene.tris )
				surfArea[t.surf] += 0.5f * sqrtf( gdot( gcross( t.e1, t.e2 ), gcross( t.e1, t.e2 ) ) );
			for ( size_t si = 0; si < scene.surfs.size(); si++ ) {
				const int sh = scene.surfs[si].shader;
				if ( sh < 0 || sh >= numShaders || !emits[sh] || !lightShaders[sh].unlit )
					continue;
				if ( surfArea[si] > 256.0f * 256.0f ) {
					gi_emitTexture[sh] = lightShaders[sh].texture;
					// as bright as its q3map_surfacelight says: lava (1200) glows four
					// times as much as the sky would
					// (as bright as the sky, as in the beta 0.0.1 release: gi_emitScale stays 1)
					emits[sh] = 0;
					numEmitting--;
				}
			}
		}

		// (light: what a glow mask's lit pixels give, per colour; zero: the shader's own
		// strength, the same all over the patch)
		struct accum_t { gvec3 c, n; float area; int shader; gvec3 mins, maxs; gvec3 light; };
		std::vector<accum_t> patches;
		// a small hash table: (surface, cube of subdivide size) -> patch
		std::vector<int> table( 1 << 16, -1 );
		std::vector<uint64_t> tableKeys( 1 << 16, 0 );

		// (one triangle of a glowing surface; surfKey tells the surfaces apart)
		auto addTri = [&]( const gvec3 &v0, const gvec3 &e1, const gvec3 &e2, const gvec3 &tn, int surfKey, int sh ) {
			const float area = 0.5f * sqrtf( gdot( gcross( e1, e2 ), gcross( e1, e2 ) ) );
			const gvec3 c = v0 + ( e1 + e2 ) * ( 1.0f / 3.0f );
			const float sub = lightShaders[sh].subdivide;
			const int64_t cx = (int64_t)floorf( c.x / sub ), cy = (int64_t)floorf( c.y / sub ), cz = (int64_t)floorf( c.z / sub );
			const uint64_t key = gi_fnv( gi_fnv( 1469598103934665603ULL, &surfKey, sizeof( surfKey ) ),
				&cx, sizeof( cx ) ) ^ ( (uint64_t)cy * 73856093ULL ) ^ ( (uint64_t)cz * 19349663ULL );
			size_t slot = key & ( table.size() - 1 );
			int idx = -1;
			while ( table[slot] >= 0 ) {
				if ( tableKeys[slot] == key ) { idx = table[slot]; break; }
				slot = ( slot + 1 ) & ( table.size() - 1 );
			}
			if ( idx < 0 ) {
				if ( patches.size() * 2 >= table.size() ) {
					// table getting full: double it and re-insert everything
					std::vector<int> nt( table.size() * 2, -1 );
					std::vector<uint64_t> nk( table.size() * 2, 0 );
					for ( size_t s = 0; s < table.size(); s++ ) {
						if ( table[s] < 0 ) continue;
						size_t ns = tableKeys[s] & ( nt.size() - 1 );
						while ( nt[ns] >= 0 ) ns = ( ns + 1 ) & ( nt.size() - 1 );
						nt[ns] = table[s]; nk[ns] = tableKeys[s];
					}
					table.swap( nt ); tableKeys.swap( nk );
					slot = key & ( table.size() - 1 );
					while ( table[slot] >= 0 ) slot = ( slot + 1 ) & ( table.size() - 1 );
				}
				idx = (int)patches.size();
				patches.push_back( { gvec3(), gvec3(), 0.0f, sh, gvec3( 1e30f, 1e30f, 1e30f ), gvec3( -1e30f, -1e30f, -1e30f ), gvec3() } );
				table[slot] = idx;
				tableKeys[slot] = key;
			}
			accum_t &a = patches[idx];
			a.c += c * area;
			a.n += tn * area;
			a.area += area;
			const gvec3 corners[3] = { v0, v0 + e1, v0 + e2 };
			for ( const gvec3 &v : corners ) {
				a.mins = gmin( a.mins, v );
				a.maxs = gmax( a.maxs, v );
			}
		};
		/*
		Surfaces with a glow mask: their lights stand where the mask is lit. Each triangle
		is walked in steps of about one mask pixel (half a unit at the least); a step on a lit spot adds its light to
		that spot. A spot up to DG_SPOT_WHOLE units long is one light of its own shape. A
		longer one (a trim's glowing line) keeps its pieces of the subdivide size, which
		are joined into strips below. Little dots near each other, of one colour, share a
		light: a console full of diodes must not become a hundred lamps. On a map with
		thousands of them (walls full of little windows) neighbours share over a wider and
		wider area, until DG_SPOT_BUDGET lights are enough: none of the light is dropped,
		and the bake's time stays in hand.
		*/
		const float DG_SPOT_WHOLE = 48.0f;
		const int DG_SPOT_BUDGET = 1000;
		std::vector<giGlowMask> masks( numShaders );
		for ( int i = 0; i < numShaders; i++ )
			if ( emits[i] && lightShaders[i].mask[0] && !lightShaders[i].maskMoves
				&& !gi_load_glow_mask( lightShaders[i].mask, lightShaders[i].maskTint, masks[i] ) )
				masks[i].w = 0;
		typedef std::array<int, 4> spotKey_t;	// surface, spot, and which repeat of the mask
		typedef std::array<int, 3> cellKey_t;	// a cube of the subdivide size
		std::map<spotKey_t, std::map<cellKey_t, accum_t>> spots;
		const accum_t nothing = { gvec3(), gvec3(), 0.0f, 0, gvec3( 1e30f, 1e30f, 1e30f ), gvec3( -1e30f, -1e30f, -1e30f ), gvec3() };
		auto addTo = []( accum_t &a, const accum_t &b ) {
			a.c += b.c;
			a.n += b.n;
			a.area += b.area;
			a.light += b.light;
			a.mins = gmin( a.mins, b.mins );
			a.maxs = gmax( a.maxs, b.maxs );
		};
		auto addMasked = [&]( const giTri &t, int sh ) {
			const giGlowMask &mask = masks[sh];
			const giLightShader &ls = lightShaders[sh];
			float st[3][2];
			for ( int k = 0; k < 3; k++ )
				for ( int i = 0; i < 2; i++ )
					st[k][i] = scene.verts[t.vert[k]].st[i] * ls.maskScale[i];
			float pixels = 1.0f;
			for ( int k = 0; k < 3; k++ ) {
				const float dx = ( st[( k + 1 ) % 3][0] - st[k][0] ) * mask.w, dy = ( st[( k + 1 ) % 3][1] - st[k][1] ) * mask.h;
				pixels = Q_max( pixels, sqrtf( dx * dx + dy * dy ) );
			}
			const gvec3 e3 = t.e2 - t.e1;
			const float edge = sqrtf( Q_max( gdot( t.e1, t.e1 ), Q_max( gdot( t.e2, t.e2 ), gdot( e3, e3 ) ) ) );
			const int steps = Com_Clampi( 4, 512, (int)ceilf( Q_min( pixels, edge * 2.0f ) ) );
			const float area = 0.5f * sqrtf( gdot( gcross( t.e1, t.e2 ), gcross( t.e1, t.e2 ) ) ) / ( (float)steps * steps );
			accum_t *last = NULL;		// the same spot and cube as the step before, mostly
			spotKey_t lastSpot = {};
			cellKey_t lastCell = {};
			for ( int j = 0; j < steps; j++ ) {
				// along each row: an upright little triangle, an upside-down one, and so on
				for ( int i = 0; i < ( steps - j ) * 2 - 1; i++ ) {
					const float third = ( i & 1 ) ? 2.0f / 3.0f : 1.0f / 3.0f;
					const float a = ( ( i >> 1 ) + third ) / steps, b = ( j + third ) / steps;
					const float s = st[0][0] + ( st[1][0] - st[0][0] ) * a + ( st[2][0] - st[0][0] ) * b;
					const float v = st[0][1] + ( st[1][1] - st[0][1] ) * a + ( st[2][1] - st[0][1] ) * b;
					const float fs = floorf( s ), fv = floorf( v );
					const int px = Q_min( mask.w - 1, (int)( ( s - fs ) * mask.w ) );
					const int py = Q_min( mask.h - 1, (int)( ( v - fv ) * mask.h ) );
					const size_t pixel = (size_t)py * mask.w + px;
					if ( mask.spot[pixel] < 0 )
						continue;
					const gvec3 pos = t.v0 + t.e1 * a + t.e2 * b;
					const spotKey_t sk = { t.surf, mask.spot[pixel], (int)fs, (int)fv };
					const cellKey_t ck = { (int)floorf( pos.x / ls.subdivide ), (int)floorf( pos.y / ls.subdivide ), (int)floorf( pos.z / ls.subdivide ) };
					if ( !last || sk != lastSpot || ck != lastCell ) {
						last = &spots[sk].emplace( ck, nothing ).first->second;
						lastSpot = sk;
						lastCell = ck;
					}
					last->shader = sh;
					last->c += pos * area;
					last->n += t.n * area;
					last->area += area;
					last->light += mask.rgb[pixel] * area;
					last->mins = gmin( last->mins, pos );
					last->maxs = gmax( last->maxs, pos );
				}
			}
		};
		for ( const giTri &t : scene.tris ) {
			const int sh = scene.surfs[t.surf].shader;
			if ( sh < 0 || sh >= numShaders || !emits[sh] )
				continue;
			if ( masks[sh].w )
				addMasked( t, sh );
			else
				addTri( t.v0, t.e1, t.e2, t.n, t.surf, sh );
		}
		{
			auto longest = []( const accum_t &a ) {
				const gvec3 d = a.maxs - a.mins;
				return Q_max( d.x, Q_max( d.y, d.z ) );
			};
			// the spots, whole or in pieces
			std::vector<accum_t> found;
			for ( const auto &spot : spots ) {
				accum_t whole = nothing;
				for ( const auto &cell : spot.second ) {
					whole.shader = cell.second.shader;
					addTo( whole, cell.second );
				}
				if ( longest( whole ) > DG_SPOT_WHOLE )
					for ( const auto &cell : spot.second )
						found.push_back( cell.second );
				else
					found.push_back( whole );
			}
			std::vector<accum_t> shared;
			for ( float cube = 32.0f; ; cube *= 2.0f ) {
				// what counts as a dot grows with the area they share
				const float dot = cube > 32.0f ? cube * 0.5f : 8.0f;
				std::map<std::array<int, 4>, std::vector<int>> dots;	// shader and cube -> its dots' lights
				shared.clear();
				for ( const accum_t &spot : found ) {
					if ( longest( spot ) >= dot ) {
						shared.push_back( spot );
						continue;
					}
					const gvec3 c = spot.c * ( 1.0f / spot.area );
					std::vector<int> &nearby = dots[{ spot.shader, (int)floorf( c.x / cube ), (int)floorf( c.y / cube ), (int)floorf( c.z / cube ) }];
					bool joined = false;
					for ( int i : nearby ) {
						const accum_t &other = shared[i];
						if ( gdot( gnorm( other.light ), gnorm( spot.light ) ) < 0.95f
							|| gdot( gnorm( other.n ), gnorm( spot.n ) ) < 0.9f
							|| fabsf( gdot( other.c * ( 1.0f / other.area ) - c, gnorm( other.n ) ) ) > 2.0f )
							continue;	// another colour, facing elsewhere, or not in one plane
						addTo( shared[i], spot );
						joined = true;
						break;
					}
					if ( !joined ) {
						nearby.push_back( (int)shared.size() );
						shared.push_back( spot );
					}
				}
				if ( (int)shared.size() <= DG_SPOT_BUDGET || cube >= 256.0f )
					break;
			}
			const size_t before = patches.size();
			patches.insert( patches.end(), shared.begin(), shared.end() );
			if ( !spots.empty() )
				dg_print( "DevoLights: %d lit spots of glow masks turned into %d lights\n", (int)spots.size(), (int)( patches.size() - before ) );
		}
		// the lamp models' glowing triangles (their surfaces numbered after the map's)
		for ( const giModelTri &m : modelTris )
			addTri( m.v0, m.e1, m.e2, m.n, (int)scene.surfs.size() + m.key, numShaders + m.shader );

		/*
		Glowing strips and panels as one light: the shader's light subdivide (q3map2's
		q3map_lightsubdivide, 60 units for ffa1's red strips) cut a strip into pieces, each
		a light of its own - right by the strip, on the ceiling just above it, each piece
		left its own pool of light, a row of spots instead of one even band. Pieces of one
		shader that lie in one plane, face the same way and touch are joined into one
		rectangle along their whole length, lit from with its exact shape (see
		gi_rect_form_factor): an even band, brightest along the strip. Only where they
		really fill a rectangle (80% or more): an L or a ring keeps its pieces, so no light
		comes from the empty space between its arms.
		*/
		{
			const int np = (int)patches.size();
			std::vector<int> parent( np );
			for ( int i = 0; i < np; i++ )
				parent[i] = i;
			std::function<int( int )> root = [&]( int i ) { return parent[i] == i ? i : ( parent[i] = root( parent[i] ) ); };
			std::vector<gvec3> nrm( np );
			for ( int i = 0; i < np; i++ )
				nrm[i] = gnorm( patches[i].n );
			// (pieces of one shader next to each other in the list: only those are compared)
			std::vector<int> order( np );
			for ( int i = 0; i < np; i++ )
				order[i] = i;
			std::sort( order.begin(), order.end(), [&]( int a, int b ) { return patches[a].shader < patches[b].shader; } );
			for ( int x = 0; x < np; x++ ) {
				const int i = order[x];
				const accum_t &a = patches[i];
				const gvec3 ca = a.c * ( 1.0f / Q_max( a.area, 1e-3f ) );
				for ( int y = x + 1; y < np; y++ ) {
					const int j = order[y];
					const accum_t &b = patches[j];
					if ( b.shader != a.shader )
						break;
					if ( gdot( nrm[i], nrm[j] ) < 0.99f )
						continue;
					const gvec3 cb = b.c * ( 1.0f / Q_max( b.area, 1e-3f ) );
					if ( fabsf( gdot( cb - ca, nrm[i] ) ) > 1.0f )
						continue;	// not in one plane
					bool touch = true;
					for ( int k = 0; k < 3 && touch; k++ ) {
						const float lo1 = k == 0 ? a.mins.x : k == 1 ? a.mins.y : a.mins.z;
						const float hi1 = k == 0 ? a.maxs.x : k == 1 ? a.maxs.y : a.maxs.z;
						const float lo2 = k == 0 ? b.mins.x : k == 1 ? b.mins.y : b.mins.z;
						const float hi2 = k == 0 ? b.maxs.x : k == 1 ? b.maxs.y : b.maxs.z;
						touch = lo1 <= hi2 + 2.0f && lo2 <= hi1 + 2.0f;
					}
					if ( touch )
						parent[root( i )] = root( j );
				}
			}
			std::vector<std::vector<int>> groups( np );
			for ( int i = 0; i < np; i++ )
				groups[root( i )].push_back( i );
			std::vector<accum_t> joined;
			int merged = 0, mergedLights = 0;
			for ( int r = 0; r < np; r++ ) {
				const std::vector<int> &g = groups[r];
				if ( g.empty() )
					continue;
				if ( g.size() == 1 ) {
					joined.push_back( patches[g[0]] );
					continue;
				}
				accum_t m = { gvec3(), gvec3(), 0.0f, patches[g[0]].shader, gvec3( 1e30f, 1e30f, 1e30f ), gvec3( -1e30f, -1e30f, -1e30f ), gvec3() };
				for ( int i : g ) {
					m.light += patches[i].light;
					m.c += patches[i].c;
					m.n += patches[i].n;
					m.area += patches[i].area;
					m.mins = gmin( m.mins, patches[i].mins );
					m.maxs = gmax( m.maxs, patches[i].maxs );
				}
				// the rectangle the group spans in its plane (the same axes the lights use below)
				const gvec3 n = gnorm( m.n );
				gvec3 corner[8];
				for ( int k = 0; k < 8; k++ )
					corner[k] = gvec3( ( k & 1 ) ? m.maxs.x : m.mins.x, ( k & 2 ) ? m.maxs.y : m.mins.y, ( k & 4 ) ? m.maxs.z : m.mins.z );
				const gvec3 world[3] = { gvec3( 1, 0, 0 ), gvec3( 0, 1, 0 ), gvec3( 0, 0, 1 ) };
				float best = -1, span[2] = { 0, 0 };
				gvec3 axisU;
				for ( const gvec3 &e : world ) {
					const gvec3 pr = e - n * gdot( e, n );
					if ( gdot( pr, pr ) < 0.1f )
						continue;
					const gvec3 u = gnorm( pr );
					float lo = 1e30f, hi = -1e30f;
					for ( const gvec3 &c : corner ) { lo = Q_min( lo, gdot( c, u ) ); hi = Q_max( hi, gdot( c, u ) ); }
					if ( hi - lo > best ) { best = hi - lo; axisU = u; }
				}
				if ( best > 0 ) {
					const gvec3 v = gnorm( gcross( n, axisU ) );
					float lo = 1e30f, hi = -1e30f;
					for ( const gvec3 &c : corner ) { lo = Q_min( lo, gdot( c, v ) ); hi = Q_max( hi, gdot( c, v ) ); }
					span[0] = best;
					span[1] = hi - lo;
				}
				const float rectArea = Q_max( 1.0f, span[0] ) * Q_max( 1.0f, span[1] );
				if ( best > 0 && m.area >= rectArea * 0.8f ) {
					joined.push_back( m );
					merged += (int)g.size();
					mergedLights++;
				} else {
					for ( int i : g )
						joined.push_back( patches[i] );
				}
			}
			if ( merged )
				dg_print( "DevoLights: %d pieces of glowing strips and panels joined into %d lights\n", merged, mergedLights );
			patches.swap( joined );
		}

		for ( const accum_t &a : patches ) {
			const float light = Q_max( a.light.x, Q_max( a.light.y, a.light.z ) );
			if ( light > 0 ? a.area < 0.01f : a.area < 1.0f )
				continue;
			devoLight_t lt;
			lt.normal = gnorm( a.n );
			lt.origin = a.c * ( 1.0f / a.area ) + lt.normal * 4.0f;	// just in front of the surface
			lt.color = lightShaders[a.shader].color;
			lt.photons = lightShaders[a.shader].value * a.area * 0.25f;
			lt.radius = Com_Clamp( 32.0f, 4096.0f, sqrtf( lt.photons ) );
			lt.size = sqrtf( a.area );
			lt.shader = a.shader;
			lt.group = a.shader;
			lt.declared = lightShaders[a.shader].declared;
			lt.fixedStrength = lightShaders[a.shader].fixedStrength;
			if ( light > 0 ) {
				// a spot of a glow mask: its own colour, and as much light as its pixels give
				lt.masked = true;
				lt.color = a.light * ( 1.0f / light );
				lt.photons = g_set.glow * light * 0.25f;
				lt.radius = Com_Clamp( 32.0f, 4096.0f, sqrtf( lt.photons ) );
			}

			// its real rectangle: of the world axes lying in the lamp's plane, the one it is
			// longest along is the rectangle's first edge (maps are mostly built on the grid)
			{
				const gvec3 n = lt.normal;
				gvec3 corner[8];
				for ( int k = 0; k < 8; k++ )
					corner[k] = gvec3( ( k & 1 ) ? a.maxs.x : a.mins.x, ( k & 2 ) ? a.maxs.y : a.mins.y, ( k & 4 ) ? a.maxs.z : a.mins.z );
				auto extent = [&]( const gvec3 &axis, float &lo, float &hi ) {
					lo = 1e30f; hi = -1e30f;
					for ( const gvec3 &c : corner ) {
						lo = Q_min( lo, gdot( c, axis ) );
						hi = Q_max( hi, gdot( c, axis ) );
					}
				};
				const gvec3 world[3] = { gvec3( 1, 0, 0 ), gvec3( 0, 1, 0 ), gvec3( 0, 0, 1 ) };
				float best = -1;
				for ( const gvec3 &e : world ) {
					const gvec3 p = e - n * gdot( e, n );
					if ( gdot( p, p ) < 0.1f )
						continue;	// (nearly) along the normal
					const gvec3 u = gnorm( p );
					float lo, hi;
					extent( u, lo, hi );
					if ( hi - lo > best ) {
						best = hi - lo;
						lt.axisU = u;
					}
				}
				if ( best > 0 ) {
					lt.axisV = gnorm( gcross( n, lt.axisU ) );
					float ulo, uhi, vlo, vhi;
					extent( lt.axisU, ulo, uhi );
					extent( lt.axisV, vlo, vhi );
					const gvec3 centroid = a.c * ( 1.0f / a.area );
					// the rectangle's middle, on the glowing surface
					lt.rectCentre = centroid + lt.axisU * ( ( ulo + uhi ) * 0.5f - gdot( centroid, lt.axisU ) )
						+ lt.axisV * ( ( vlo + vhi ) * 0.5f - gdot( centroid, lt.axisV ) );
					lt.halfU = Q_max( 0.25f, ( uhi - ulo ) * 0.5f );
					lt.halfV = Q_max( 0.25f, ( vhi - vlo ) * 0.5f );
				}
			}
			gi_lights.push_back( lt );
		}
	}

	// light entities kept in the BSP
	{
		std::vector<giPointLight> ents;
		const lump_t &le = header->lumps[LUMP_ENTITIES];
		gi_parse_lights( (const char *)( fileBase + le.fileofs ), le.filelen, ents );
		for ( const giPointLight &e : ents ) {
			devoLight_t lt;
			lt.origin = e.origin;
			lt.normal = gvec3();
			const float m = Q_max( e.color.x, Q_max( e.color.y, e.color.z ) );
			lt.color = m > 0 ? e.color * ( 1.0f / m ) : gvec3( 1, 1, 1 );
			lt.photons = m;
			lt.radius = Com_Clamp( 32.0f, 4096.0f, e.radius );
			lt.size = 0;
			lt.shader = -1;
			lt.group = gi_entityGroup;
			gi_lights.push_back( lt );
		}
	}

	/*
	Flares: the glowing sprites q3map2 leaves where a light entity with a flare stood
	(the crystal torches of ffa4, the red and blue lamps of ffa5). The light entity
	itself is gone from the BSP, so without this the rooms it lit stayed dark: only
	the sprite was left. Each flare becomes a point light of its light's colour (the
	flare keeps it); its strength starts at a typical light entity's (300) and the
	calibration matches every one of them to the original lightmaps, one group per
	flare shader and then per lamp - so they light, bounce and shine live like any
	other lamp, in whatever colour a map gives them.
	*/
	{
		const lump_t &ls = header->lumps[LUMP_SURFACES];
		const dsurface_t *ds = (const dsurface_t *)( fileBase + ls.fileofs );
		const int numSurfs = ls.filelen / (int)sizeof( dsurface_t );
		// a flare that kept no colour takes its shader's other flares' colour
		std::vector<gvec3> shaderColour( Q_max( 1, numShaders ) );
		std::vector<int> shaderCount( Q_max( 1, numShaders ), 0 );
		for ( int s = 0; s < numSurfs; s++ ) {
			const int sh = LittleLong( ds[s].shaderNum );
			if ( LittleLong( ds[s].surfaceType ) != MST_FLARE || sh < 0 || sh >= numShaders )
				continue;
			const gvec3 c( LittleFloat( ds[s].lightmapVecs[0][0] ), LittleFloat( ds[s].lightmapVecs[0][1] ), LittleFloat( ds[s].lightmapVecs[0][2] ) );
			const float m = Q_max( c.x, Q_max( c.y, c.z ) );
			if ( m > 1e-3f ) {
				shaderColour[sh] += c * ( 1.0f / m );
				shaderCount[sh]++;
			}
		}
		int numFlares = 0;
		const float photons = 300.0f * 7500.0f;		// a light entity of 300, as q3map2 counts it
		for ( int s = 0; s < numSurfs; s++ ) {
			const int sh = LittleLong( ds[s].shaderNum );
			if ( LittleLong( ds[s].surfaceType ) != MST_FLARE || sh < 0 || sh >= numShaders )
				continue;
			if ( scene.shaders[sh].surfaceFlags & SURF_SKY )
				continue;
			gvec3 c( LittleFloat( ds[s].lightmapVecs[0][0] ), LittleFloat( ds[s].lightmapVecs[0][1] ), LittleFloat( ds[s].lightmapVecs[0][2] ) );
			float m = Q_max( c.x, Q_max( c.y, c.z ) );
			if ( m <= 1e-3f ) {
				c = shaderCount[sh] ? shaderColour[sh] * ( 1.0f / shaderCount[sh] ) : gvec3( 1, 1, 1 );
				m = Q_max( c.x, Q_max( c.y, c.z ) );
			}
			devoLight_t lt;
			lt.origin = gvec3( LittleFloat( ds[s].lightmapOrigin[0] ), LittleFloat( ds[s].lightmapOrigin[1] ), LittleFloat( ds[s].lightmapOrigin[2] ) );
			lt.normal = gvec3();		// shines all around, like the light entity it stands for
			lt.color = c * ( 1.0f / Q_max( m, 1e-3f ) );
			lt.photons = photons;
			lt.radius = Com_Clamp( 32.0f, 4096.0f, sqrtf( photons ) );
			lt.size = 0;
			// (its shader is its lamp type: the calibration measures each flare on its own,
			// within reach of the others of its kind)
			lt.shader = sh;
			lt.group = sh;
			// the sprite is the light: whatever it glows inside of (ffa4's crystals) lets it out
			lt.clearance = DEVOGI_FLARE_CLEARANCE;
			lt.softRadius = DEVOGI_FLARE_SOFT;
			gi_lights.push_back( lt );
			numFlares++;
		}
		if ( numFlares )
			dg_print( "DevoLights: %d flares turned into lights\n", numFlares );
	}

	/*
	Glowing effects: fx_runner entities playing an effect that is a light source - its
	name says so (fire, flame, torch, glow, light, lamp, plasma, ember, brazier, candle)
	and it has glowing particles (gi_effect_light_color). Like flares they are often all
	that is left of the light entities the compiler removed: ffa2 is lit by its torches'
	fires alone. Each becomes a point light of the effect's own colour, treated as a
	flare: it shines out of its own torch, its shadows soften with distance, and it has
	the flares' fixed strength. A coloured one (fire) is drawn live in high spec; low
	spec bakes it like every other lamp.
	*/
	{
		const lump_t &le = header->lumps[LUMP_ENTITIES];
		std::vector<char> text( (const char *)( fileBase + le.fileofs ), (const char *)( fileBase + le.fileofs ) + le.filelen );
		text.push_back( 0 );
		const char *p = text.data();
		static const char *const kLightWords[] = { "fire", "flame", "torch", "glow", "light", "lamp", "plasma", "ember", "brazier", "candle" };
		std::map<std::string, std::pair<bool, gvec3>> colours;	// effect file -> its light, if any
		int numEffects = 0;
		while ( 1 ) {
			const char *token = COM_ParseExt( &p, qtrue );
			if ( !token[0] )
				break;
			if ( token[0] != '{' )
				continue;
			char classname[64] = "", fxFile[MAX_QPATH] = "";
			float origin[3] = { 0, 0, 0 };
			while ( 1 ) {
				char key[64];
				token = COM_ParseExt( &p, qtrue );
				if ( !token[0] || token[0] == '}' )
					break;
				Q_strncpyz( key, token, sizeof( key ) );
				token = COM_ParseExt( &p, qtrue );
				if ( !token[0] )
					break;
				if ( !Q_stricmp( key, "classname" ) )
					Q_strncpyz( classname, token, sizeof( classname ) );
				else if ( !Q_stricmp( key, "fxFile" ) )
					Q_strncpyz( fxFile, token, sizeof( fxFile ) );
				else if ( !Q_stricmp( key, "origin" ) )
					sscanf( token, "%f %f %f", &origin[0], &origin[1], &origin[2] );
			}
			if ( Q_stricmp( classname, "fx_runner" ) || !fxFile[0] )
				continue;
			char lower[MAX_QPATH];
			Q_strncpyz( lower, fxFile, sizeof( lower ) );
			for ( char *c = lower; *c; c++ )
				*c = (char)tolower( (unsigned char)*c );
			bool named = false;
			for ( const char *w : kLightWords )
				named = named || strstr( lower, w ) != NULL;
			if ( !named )
				continue;
			auto it = colours.find( lower );
			if ( it == colours.end() ) {
				gvec3 c;
				const bool glows = gi_effect_light_color( fxFile, c );
				it = colours.emplace( lower, std::make_pair( glows, c ) ).first;
			}
			if ( !it->second.first )
				continue;	// nothing in it glows
			devoLight_t lt;
			lt.origin = gvec3( origin[0], origin[1], origin[2] );
			lt.normal = gvec3();
			lt.color = it->second.second;
			// three times as strong, with a soft core: about as bright right by the flame as
			// a plain point light, much further reach (2.4x at 256 units, 2.8x at 512)
			lt.photons = 3.0f * 300.0f * 7500.0f;
			lt.core2 = DG_FIRE_CORE * DG_FIRE_CORE;
			lt.radius = Com_Clamp( 32.0f, 4096.0f, sqrtf( lt.photons ) );
			lt.size = 0;
			lt.shader = -1;
			lt.group = gi_fireGroup;
			lt.clearance = DEVOGI_FLARE_CLEARANCE;
			lt.softRadius = DEVOGI_FLARE_SOFT;
			gi_lights.push_back( lt );
			numEffects++;
		}
		if ( numEffects )
			dg_print( "DevoLights: %d glowing effects turned into lights (%d kinds)\n", numEffects, (int)colours.size() );
		gi_share_fires( fileBase, header );
	}

	/*
	A fingerprint of everything the lights are made from: the name and the text of
	every shader the map uses (token by token, so comments and spacing don't count).
	It is part of the cache key, so a new shader pack makes maps bake again. It only
	depends on inputs, never on computed values, so the game and the compiler always
	agree on it.
	*/
	gi_lightsHash = 1469598103934665603ULL;
	for ( int i = 0; i < numAll; i++ ) {
		// (the lamp models' shaders too: a changed lamp shader bakes the map again)
		const char *shaderName = i < numShaders ? in[i].shader : modelShaderNames[i - numShaders].c_str();
		gi_lightsHash = gi_fnv( gi_lightsHash, shaderName, strlen( shaderName ) + 1 );
		const char *p = R_DevoGI_FindShaderText( shaderName );
		if ( !p )
			continue;
		int depth = 0;
		while ( 1 ) {
			const char *token = COM_ParseExt( &p, qtrue );
			if ( !token[0] )
				break;
			gi_lightsHash = gi_fnv( gi_lightsHash, token, strlen( token ) + 1 );
			if ( token[0] == '{' ) depth++;
			else if ( token[0] == '}' && --depth <= 0 ) break;
		}
	}

	dg_print( "DevoLights: %s: %d lights from %d emitting shaders, %s (%dms)\n",
		mapName, (int)gi_lights.size(), numEmitting, gi_hasSun ? "sun found" : "no sun",
		dg_ms() - startTime );
}

/*
===========================================================================
The public side: resolution, cache key, cache file, light accessors
(see devogi_core.h)
===========================================================================
*/

// r_devoGI_scale (1 to 16), within what the GPU can hold (maxScale)
int DG_ChooseScale( const dgSettings &settings, int maxScale )
{
	// any whole number from 1 to 16: the same resolution increase for every surface,
	// as long as one page still fits in a GPU texture (128 * scale <= its size limit)
	return Com_Clampi( 1, Q_max( 1, Q_min( 16, maxScale ) ), settings.scale );
}

uint64_t DG_BspHash( const byte *bsp )
{
	return gi_bsp_hash( bsp, (const dheader_t *)bsp );
}

/*
The cache key. Shader texts are no longer part of it: a changed shader or texture is
told apart (DG_MaterialsChanged), so the player can choose to bake again. Files made
before kept the shader texts in their key; they stay valid while those texts do.
*/
static std::unordered_map<uint64_t, uint64_t> gi_legacySettingsHash;

static uint64_t gi_settings_hash( int scale ) {
	const uint64_t h = gi_settings_hash_ex( scale, 0 );
	gi_legacySettingsHash[h] = gi_settings_hash_ex( scale, g_set.relight ? gi_lightsHash : 0 );
	return h;
}

static bool gi_acceptAnySettings;

void DG_SetAcceptAnySettings( bool on )
{
	gi_acceptAnySettings = on;
}

/*
EQ bakes (extreme quality, the compiler's -extreme): made to ship with a map or to
download, so the game uses them whatever the player's quality settings. Their key
names only what must match: the bake version and high or low spec. Their
resolution is their own (DG_ReadCache), as long as
the GPU can hold it (DG_SetMaxScale).
*/
static uint64_t gi_extreme_hash( void ) {
	char buf[96];
	Com_sprintf( buf, sizeof( buf ), "DevoGI extreme v%d live%d", DEVOGI_VERSION,
		g_set.liveOnly ? DEVOGI_LIVE_REVISION : DEVOGI_LOW_REVISION );
	return gi_fnv( 1469598103934665603ULL, buf, strlen( buf ) );
}

uint64_t DG_ExtremeSettingsHash( const dgSettings &settings )
{
	g_set = settings;
	return gi_extreme_hash();
}

static int gi_maxScale = 16;
void DG_SetMaxScale( int maxScale )
{
	gi_maxScale = Com_Clampi( 1, 16, maxScale );
}

static bool gi_settings_match( uint64_t inFile, uint64_t wanted ) {
	if ( inFile == wanted || gi_acceptAnySettings || inFile == gi_extreme_hash() )
		return true;
	const auto it = gi_legacySettingsHash.find( wanted );
	return it != gi_legacySettingsHash.end() && it->second == inFile;
}

uint64_t DG_SettingsHash( const dgSettings &settings, int scale )
{
	g_set = settings;
	return gi_settings_hash( scale );
}

// the image files a name (without extension) can stand for, every extension an image
// loader may pick, with their sizes: a replaced or newly added one changes this
static uint64_t gi_image_stamp( const std::string &name ) {
	if ( !g_host || !g_host->fileSize )
		return 0;
	static const char *exts[] = { ".png", ".tga", ".jpg", ".jpeg", ".dds", ".webp" };
	uint64_t h = 1469598103934665603ULL;
	bool any = false;
	for ( const char *ext : exts ) {
		const long long size = g_host->fileSize( ( name + ext ).c_str() );
		if ( size < 0 )
			continue;
		any = true;
		h = gi_fnv( h, ext, strlen( ext ) );
		h = gi_fnv( h, &size, sizeof( size ) );
	}
	return any ? h : 0;
}

// the "MATS" section: shader texts' fingerprint, then every image read with its stamp
static std::vector<byte> gi_materials( void ) {
	std::vector<std::string> names;
	{
		std::lock_guard<std::mutex> lock( gi_usedImagesLock );
		names.assign( gi_usedImages.begin(), gi_usedImages.end() );
	}
	std::sort( names.begin(), names.end() );
	std::vector<byte> m;
	const uint64_t sh = gi_lightsHash;
	const int32_t n = (int32_t)names.size();
	m.insert( m.end(), (const byte *)&sh, (const byte *)&sh + 8 );
	m.insert( m.end(), (const byte *)&n, (const byte *)&n + 4 );
	for ( const std::string &name : names ) {
		const int32_t len = (int32_t)name.size();
		const uint64_t stamp = gi_image_stamp( name );
		m.insert( m.end(), (const byte *)&len, (const byte *)&len + 4 );
		m.insert( m.end(), name.begin(), name.end() );
		m.insert( m.end(), (const byte *)&stamp, (const byte *)&stamp + 8 );
	}
	return m;
}

bool DG_MaterialsChanged( const uint8_t *mats, size_t length )
{
	if ( !mats || length < 12 )
		return false;		// made before materials were recorded
	uint64_t sh;
	int32_t n;
	memcpy( &sh, mats, 8 );
	memcpy( &n, mats + 8, 4 );
	bool changed = false;
	if ( sh != gi_lightsHash ) {
		dg_print( "DevoGI: the map's shaders changed since the bake\n" );
		changed = true;
	}
	size_t at = 12;
	int shown = 0;
	for ( int32_t i = 0; i < n; i++ ) {
		int32_t len;
		if ( length - at < 4 )
			break;
		memcpy( &len, mats + at, 4 );
		at += 4;
		if ( len < 0 || length - at < (size_t)len + 8 )
			break;
		const std::string name( (const char *)mats + at, (size_t)len );
		at += len;
		uint64_t stamp;
		memcpy( &stamp, mats + at, 8 );
		at += 8;
		if ( stamp != gi_image_stamp( name ) ) {
			if ( shown++ < 8 )
				dg_print( "DevoGI: texture changed since the bake: %s\n", name.c_str() );
			changed = true;
		}
	}
	if ( shown > 8 )
		dg_print( "DevoGI: ... and %d more textures\n", shown - 8 );
	return changed;
}

size_t DG_CacheSectionsOffset( const uint8_t *head, size_t length )
{
	if ( !head || length < sizeof( devogiHeader_t ) )
		return 0;
	devogiHeader_t h;
	memcpy( &h, head, sizeof( h ) );
	if ( memcmp( h.magic, "DVGI", 4 ) || h.lightmapBytes < 0 || h.numVertexColors < 0 )
		return 0;
	return sizeof( devogiHeader_t ) + (size_t)h.lightmapBytes + (size_t)h.numVertexColors * 4;
}

/*
After the lightmaps and vertex colours, the file holds tagged sections, so new
kinds of data can be added later without breaking the layout:

  "BNCE"  int32 bouncePageSize, int32 relit, then the bounce lightmaps (RGBA,
          A = sun visibility)
  "PRBE"  float origin[3], float spacing, int32 dims[3], then 18 half floats
          per probe (bounce light), one valid byte per probe, one sun-visibility
          byte per probe, then 18 half floats per probe (direct light)
  "LITE"  int32 count, count x dgFixture, int32 hasSun, float sunDir[3],
          float sunRgb[3]

Each section is: 4-byte tag, int32 size of what follows, the data.
*/
static void gi_put( std::vector<byte> &f, const void *data, size_t size ) {
	const size_t at = f.size();
	f.resize( at + size );
	if ( size )
		memcpy( f.data() + at, data, size );
}

static void gi_put_i32( std::vector<byte> &f, int32_t v ) {
	gi_put( f, &v, 4 );
}

// starts a section: returns where its size goes, filled in by gi_section_end
static size_t gi_section_begin( std::vector<byte> &f, const char tag[4] ) {
	gi_put( f, tag, 4 );
	gi_put_i32( f, 0 );
	return f.size();
}

static void gi_section_end( std::vector<byte> &f, size_t start ) {
	const int32_t size = (int32_t)( f.size() - start );
	memcpy( f.data() + start - 4, &size, 4 );
}

std::vector<byte> DG_WriteCache( uint64_t bspHash, uint64_t settingsHash, const dgResult &result )
{
	const int numVC = (int)( result.vertexColors.size() / 4 );
	devogiHeader_t h;
	memcpy( h.magic, "DVGI", 4 );
	h.version = DEVOGI_VERSION;
	h.bspHash = bspHash;
	h.settingsHash = settingsHash;
	h.lightmapBytes = (int32_t)result.lightmaps.size();
	h.pageSize = result.pageSize;
	h.numVertexColors = numVC;

	std::vector<byte> file;
	gi_put( file, &h, sizeof( h ) );
	gi_put( file, result.lightmaps.data(), result.lightmaps.size() );
	gi_put( file, result.vertexColors.data(), (size_t)numVC * 4 );

	size_t s = gi_section_begin( file, "MATS" );	// first: hosts may read just this one
	const std::vector<byte> mats = gi_materials();
	gi_put( file, mats.data(), mats.size() );
	gi_section_end( file, s );

	const dgLiveLighting &live = result.live;
	s = gi_section_begin( file, "BNCE" );
	gi_put_i32( file, live.bouncePageSize );
	gi_put_i32( file, live.relit ? 1 : 0 );
	gi_put( file, live.bounce.data(), live.bounce.size() );
	gi_section_end( file, s );

	s = gi_section_begin( file, "PRBE" );
	gi_put( file, live.probeOrigin, sizeof( live.probeOrigin ) );
	gi_put( file, &live.probeSpacing, 4 );
	gi_put( file, live.probeDims, sizeof( live.probeDims ) );
	gi_put( file, live.probes.data(), live.probes.size() * 2 );
	gi_put( file, live.probeValid.data(), live.probeValid.size() );
	gi_put( file, live.probeSun.data(), live.probeSun.size() );
	gi_put( file, live.probesDirect.data(), live.probesDirect.size() * 2 );
	gi_section_end( file, s );

	s = gi_section_begin( file, "LITE" );
	gi_put_i32( file, (int32_t)live.fixtures.size() );
	gi_put( file, live.fixtures.data(), live.fixtures.size() * sizeof( dgFixture ) );
	gi_put_i32( file, live.hasSun ? 1 : 0 );
	gi_put( file, live.sunDir, sizeof( live.sunDir ) );
	gi_put( file, live.sunRgb, sizeof( live.sunRgb ) );
	gi_section_end( file, s );

	// lamp tiers: lamps baked into the live layer, and their shadow masks
	s = gi_section_begin( file, "MASK" );
	gi_put_i32( file, live.lampsBaked ? 1 : 0 );
	gi_put( file, live.lampMask.data(), live.lampMask.size() );
	gi_section_end( file, s );

	// low spec: where the direct light comes from (see dgLiveLighting::lightDir)
	if ( !live.lightDir.empty() ) {
		s = gi_section_begin( file, "LDIR" );
		gi_put( file, live.lightDir.data(), live.lightDir.size() );
		gi_section_end( file, s );
	}

	// surfaces that got their own lightmap spot (see dgLightmapMove)
	s = gi_section_begin( file, "MOVE" );
	gi_put_i32( file, (int32_t)result.lightmapMoves.size() );
	gi_put( file, result.lightmapMoves.data(), result.lightmapMoves.size() * sizeof( dgLightmapMove ) );
	gi_section_end( file, s );

	// the light sources' light on vertex-lit map models (see dgResult::vertexLamps)
	if ( !result.vertexLamps.empty() ) {
		s = gi_section_begin( file, "VLMP" );
		gi_put( file, result.vertexLamps.data(), result.vertexLamps.size() );
		gi_section_end( file, s );
	}
	return file;
}

// reads the tagged sections (unknown ones are skipped); false if one is damaged
static bool gi_read_sections( const byte *p, const byte *end, dgResult &result ) {
	dgLiveLighting &live = result.live;
	live = dgLiveLighting();
	result.lightmapMoves.clear();
	result.materials.clear();
	result.vertexLamps.clear();
	while ( end - p >= 8 ) {
		char tag[4];
		int32_t size;
		memcpy( tag, p, 4 );
		memcpy( &size, p + 4, 4 );
		p += 8;
		if ( size < 0 || size > end - p )
			return false;
		const byte *q = p, *qend = p + size;
		auto get = [&]( void *out, size_t n ) {
			if ( (size_t)( qend - q ) < n )
				return false;
			memcpy( out, q, n );
			q += n;
			return true;
		};
		if ( !memcmp( tag, "BNCE", 4 ) ) {
			int32_t bs = 0, relit = 0;
			if ( !get( &bs, 4 ) || !get( &relit, 4 ) )
				return false;
			live.bouncePageSize = bs;
			live.relit = relit != 0;
			live.bounce.assign( q, qend );
		}
		else if ( !memcmp( tag, "PRBE", 4 ) ) {
			if ( !get( live.probeOrigin, 12 ) || !get( &live.probeSpacing, 4 ) || !get( live.probeDims, 12 ) )
				return false;
			const size_t count = (size_t)Q_max( 0, live.probeDims[0] ) * Q_max( 0, live.probeDims[1] ) * Q_max( 0, live.probeDims[2] );
			if ( (size_t)( qend - q ) != count * 18 * 2 * 2 + count * 2 )
				return false;
			live.probes.resize( count * 18 );
			get( live.probes.data(), count * 36 );
			live.probeValid.assign( q, q + count );
			live.probeSun.assign( q + count, q + count * 2 );
			q += count * 2;
			live.probesDirect.resize( count * 18 );
			get( live.probesDirect.data(), count * 36 );
		}
		else if ( !memcmp( tag, "LITE", 4 ) ) {
			int32_t n = 0, sun = 0;
			if ( !get( &n, 4 ) || n < 0 || (size_t)( qend - q ) < (size_t)n * sizeof( dgFixture ) )
				return false;
			live.fixtures.resize( n );
			get( live.fixtures.data(), (size_t)n * sizeof( dgFixture ) );
			if ( !get( &sun, 4 ) || !get( live.sunDir, 12 ) || !get( live.sunRgb, 12 ) )
				return false;
			live.hasSun = sun != 0;
		}
		else if ( !memcmp( tag, "MASK", 4 ) ) {
			int32_t baked = 0;
			if ( !get( &baked, 4 ) )
				return false;
			live.lampsBaked = baked != 0;
			live.lampMask.assign( q, qend );
		}
		else if ( !memcmp( tag, "LDIR", 4 ) ) {
			live.lightDir.assign( q, qend );
		}
		else if ( !memcmp( tag, "VLMP", 4 ) ) {
			result.vertexLamps.assign( q, qend );
		}
		else if ( !memcmp( tag, "MATS", 4 ) ) {
			result.materials.assign( q, qend );
		}
		else if ( !memcmp( tag, "MOVE", 4 ) ) {
			int32_t n = 0;
			if ( !get( &n, 4 ) || n < 0 || (size_t)( qend - q ) != (size_t)n * sizeof( dgLightmapMove ) )
				return false;
			result.lightmapMoves.resize( n );
			get( result.lightmapMoves.data(), (size_t)n * sizeof( dgLightmapMove ) );
		}
		p = qend;
	}
	return p == end;
}

// only accepts a file made for exactly this BSP, these settings and this resolution
bool DG_FixtureColored( const dgFixture &fx )
{
	// High spec bakes coloured lamps and fire like every other lamp - their light and
	// soft shadows in the lightmap, their highlights live - so no lamp is drawn live in
	// full any more: no lamp is "coloured" for the renderer. (gi_is_colored stays for
	// nothing else.)
	(void)fx;
	return false;
}

size_t DG_CacheHeaderSize( void )
{
	return sizeof( devogiHeader_t );
}

bool DG_CacheHeaderMatches( const byte *head, size_t length, uint64_t bspHash, uint64_t settingsHash )
{
	if ( !head || length < sizeof( devogiHeader_t ) )
		return false;
	devogiHeader_t h;
	memcpy( &h, head, sizeof( h ) );
	return !memcmp( h.magic, "DVGI", 4 ) && h.version == DEVOGI_VERSION
		&& h.bspHash == bspHash && gi_settings_match( h.settingsHash, settingsHash );
}

bool DG_ReadCache( const byte *data, size_t length, const byte *bsp,
	uint64_t bspHash, uint64_t settingsHash, int scale, dgResult &result )
{
	if ( !data || length < sizeof( devogiHeader_t ) )
		return false;
	devogiHeader_t h;
	memcpy( &h, data, sizeof( h ) );

	const dheader_t *header = (const dheader_t *)bsp;
	const int numDrawVerts = header->lumps[LUMP_DRAWVERTS].filelen / (int)sizeof( mapVert_t );
	const int numSurfs = header->lumps[LUMP_SURFACES].filelen / (int)sizeof( dsurface_t );
	const int bspPages = header->lumps[LUMP_LIGHTMAPS].filelen / ( DEVOGI_BSP_LM_SIZE * DEVOGI_BSP_LM_SIZE * 3 );
	int pageSize = DEVOGI_BSP_LM_SIZE * scale;
	// an EQ bake has its own resolution: any the GPU can hold
	if ( h.settingsHash == gi_extreme_hash() && h.pageSize > 0 && h.pageSize % DEVOGI_BSP_LM_SIZE == 0
		&& h.pageSize / DEVOGI_BSP_LM_SIZE <= gi_maxScale )
		pageSize = h.pageSize;
	const size_t pageBytes = (size_t)pageSize * pageSize * 3;
	// the BSP's own pages, plus any new ones for surfaces that got their own spot
	const size_t outBytes = h.lightmapBytes > 0 ? (size_t)h.lightmapBytes : 0;
	const int numPages = (int)( outBytes / pageBytes );

	if ( memcmp( h.magic, "DVGI", 4 ) || h.version != DEVOGI_VERSION
		|| h.bspHash != bspHash || !gi_settings_match( h.settingsHash, settingsHash )
		|| outBytes % pageBytes != 0 || numPages < bspPages || h.pageSize != pageSize
		|| ( h.numVertexColors != 0 && h.numVertexColors != numDrawVerts )
		|| length < sizeof( devogiHeader_t ) + outBytes + (size_t)h.numVertexColors * 4 )
		return false;

	const byte *p = data + sizeof( devogiHeader_t );
	const byte *sections = p + outBytes + (size_t)h.numVertexColors * 4;
	if ( !gi_read_sections( sections, data + length, result ) )
		return false;
	// the masks: whole layers, as many as the lamps needed (at least two)
	{
		dgLiveLighting &live = result.live;
		const size_t layer = live.bounce.size();	// one RGBA byte quad per bounce pixel
		if ( layer > 0 && live.lampMask.size() == layer )
			live.lampMask.resize( layer * dgLiveLighting::maskLayersMin, 0 );
		else if ( !live.lampMask.empty() && ( layer == 0 || live.lampMask.size() % layer != 0
			|| live.lampMask.size() / layer > (size_t)dgLiveLighting::maskLayersMax ) )
			live.lampMask.clear();	// some other size: damaged, live lamps stay baked only
		if ( live.lightDir.size() != layer )
			live.lightDir.clear();
	}
	for ( const dgLightmapMove &m : result.lightmapMoves )
		if ( m.surf < 0 || m.surf >= numSurfs || m.page < bspPages || m.page >= numPages || m.scale < 1 || m.scale > 8 )
			return false;	// damaged
	if ( result.lightmapMoves.empty() && numPages != bspPages )
		return false;
	result.pageSize = pageSize;
	result.lightmaps.assign( p, p + outBytes );
	result.vertexColors.assign( p + outBytes, sections );
	return true;
}

/*
Smooth shading for the renderer: the normals gi_smooth_normals gives faceted
round walls in the bake, written into a BSP loaded in memory, so per-pixel
light drawn live (the sun, lamps) runs smoothly across them too, instead of
showing every flat face of the wall as its own stripe.
*/
void DG_SmoothMapNormals( byte *bsp )
{
	const dheader_t *header = (const dheader_t *)bsp;
	giScene *scene = new giScene();
	const lump_t &l = header->lumps[LUMP_SHADERS];
	const dshader_t *sh = (const dshader_t *)( bsp + l.fileofs );
	const int count = l.filelen / (int)sizeof( dshader_t );
	scene->shaders.resize( Q_max( 1, count ) );
	for ( int i = 0; i < count; i++ ) {	// only which surfaces are sky or invisible matters here
		scene->shaders[i].surfaceFlags = LittleLong( sh[i].surfaceFlags );
		scene->shaders[i].contentFlags = LittleLong( sh[i].contentFlags );
	}
	gi_build_geometry( *scene, bsp, header );

	const lump_t &lv = header->lumps[LUMP_DRAWVERTS];
	mapVert_t *dv = (mapVert_t *)( bsp + lv.fileofs );
	const int numVerts = lv.filelen / (int)sizeof( mapVert_t );
	for ( const giVert &gv : scene->verts ) {
		if ( gv.bspVert < 0 || gv.bspVert >= numVerts )
			continue;
		dv[gv.bspVert].normal[0] = LittleFloat( gv.normal.x );
		dv[gv.bspVert].normal[1] = LittleFloat( gv.normal.y );
		dv[gv.bspVert].normal[2] = LittleFloat( gv.normal.z );
	}
	delete scene;
}

int DG_NumPages( const dgResult &result )
{
	const size_t pageBytes = (size_t)result.pageSize * result.pageSize * 3;
	return pageBytes ? (int)( result.lightmaps.size() / pageBytes ) : 0;
}

// moves each surface's lightmap coordinates (style slot 0) to its new spot and points it at its new page
void DG_ApplyLightmapMoves( byte *bsp, const std::vector<dgLightmapMove> &moves )
{
	const dheader_t *header = (const dheader_t *)bsp;
	const lump_t &ls = header->lumps[LUMP_SURFACES];
	const lump_t &lv = header->lumps[LUMP_DRAWVERTS];
	dsurface_t *surfs = (dsurface_t *)( bsp + ls.fileofs );
	mapVert_t *verts = (mapVert_t *)( bsp + lv.fileofs );
	const int numSurfs = ls.filelen / (int)sizeof( dsurface_t );
	const int numVerts = lv.filelen / (int)sizeof( mapVert_t );
	for ( const dgLightmapMove &m : moves ) {
		if ( m.surf < 0 || m.surf >= numSurfs )
			continue;
		dsurface_t &s = surfs[m.surf];
		s.lightmapNum[0] = LittleLong( m.page );
		const int first = LittleLong( s.firstVert ), nv = LittleLong( s.numVerts );
		for ( int v = first; v < first + nv; v++ ) {
			if ( v < 0 || v >= numVerts )
				continue;
			const float scale = (float)Q_max( 1, m.scale );
			verts[v].lightmap[0][0] = LittleFloat( LittleFloat( verts[v].lightmap[0][0] ) * scale + m.dx / (float)DEVOGI_BSP_LM_SIZE );
			verts[v].lightmap[0][1] = LittleFloat( LittleFloat( verts[v].lightmap[0][1] ) * scale + m.dy / (float)DEVOGI_BSP_LM_SIZE );
		}
	}
}

int DG_NumLights( void )
{
	return (int)gi_lights.size();
}

void DG_GetLight( int index, dgLightInfo &out )
{
	const devoLight_t &lt = gi_lights[index];
	out.origin[0] = lt.origin.x; out.origin[1] = lt.origin.y; out.origin[2] = lt.origin.z;
	out.color[0] = lt.color.x; out.color[1] = lt.color.y; out.color[2] = lt.color.z;
	out.photons = lt.photons;
	out.radius = lt.radius;
}

bool DG_GetSun( float dir[3], float color[3], float *intensity )
{
	if ( !gi_hasSun )
		return false;
	dir[0] = gi_sunDir.x; dir[1] = gi_sunDir.y; dir[2] = gi_sunDir.z;
	color[0] = gi_sunColor.x; color[1] = gi_sunColor.y; color[2] = gi_sunColor.z;
	*intensity = gi_sunIntensity;
	return true;
}

const char *DG_LightsMapName( void )
{
	return gi_lightsMap;
}

// the engine's tokenizer, for hosts that read shader scripts themselves (see devogi_core.h)
const char *DG_ParseToken( const char **text, bool allowLineBreaks )
{
	return COM_ParseExt( text, allowLineBreaks );
}
