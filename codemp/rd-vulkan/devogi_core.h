/*
===========================================================================
DevoGI core - the lighting bake, shared by the DevoJK renderer and DevoQ3Map2

This is the public interface of devogi_core.cpp. The same two files are
compiled into the game's renderer (which bakes a map on its first load) and
into the DevoQ3Map2 compiler (which can bake a map ahead of time with
"-devogi"). Because both run exactly the same code with the same settings,
a bake file (<map>_HI_GI.DAT / _LO_GI.DAT) made by the compiler is accepted by the game as-is.

The core knows nothing about the game engine or the compiler. Everything it
needs from the outside world goes through a small "host" (dgHost below):
printing, a clock, loading images, finding shader text and showing progress.

If you change devogi_core.cpp or this header, copy both files to the other
project too (DevoJK: codemp/rd-vulkan/, DevoQ3Map2: src/), and bump
DEVOGI_VERSION in the .cpp when old bake files should be rebuilt.

Part of DevoJK by Devoted, licensed under GPLv2.
===========================================================================
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Every setting of the bake. The defaults here are the game's defaults: if a player
// never touched an r_devoGI_* setting, a bake made with these values matches theirs.
struct dgSettings {
	int		scale		= 4;		// lightmap resolution multiplier (1, 2, 4 or 8)
	int		rays		= 128;		// rays per bounce-light sample
	int		bounces		= 8;		// light bounces
	int		liveBounces	= 24;		// light bounces of the bounce-only light used by live lighting (1-32)
	float	lampBoost	= 1.5f;		// lamps this many times stronger than the original map, reaching
								// further by its square root (the sun stays as it is)
	float	liveSky		= 6.0f;		// sky light in the live layer, times 'sky': with no sun baked in,
									// the sky all around is what lights the shade (like a skylight)
	int		liveOnly	= 0;		// 1: bake only what live lighting (r_devoGI_live 1) uses - the live
									// layer, lamps, probes - and skip the full bake's own bounce light
	float	sunBounceBlur = 160.0f;	// live layer: how wide the sun's bounce light is spread (pillow soft)
	float	aa			= 2.0f;		// shadow anti-aliasing width, in texels
	float	sheen		= 0.12f;	// baked glossy sheen
	float	intensity	= 1.0f;		// bounce light strength
	float	exposure	= 1.0f;		// overall brightness
	float	sky			= 0.5f;		// ambient light from visible sky
	float	saturation	= 1.6f;		// colour bleeding strength
	float	ao			= 1.6f;		// ambient occlusion on bounce light (2 = full)
	float	aoDistance	= 256.0f;	// ambient occlusion range in game units: wide = soft
	float	aoDirect	= 0.15f;	// contact darkening when a map can't be relit
	float	glow		= 4000.0f;	// starting strength of glowing lamps without q3map_surfacelight
	int		relight		= 1;		// trace direct light from the map's own lights
	int		entityLights = 1;		// use light entities left in the BSP
	int		threads		= 0;		// worker threads (0 = all CPU cores)
	int		gpu			= 1;		// trace the bake's rays on the GPU when there is one (same result, faster)
	float	normalMaps	= 1.0f;		// how strongly normal maps bend the baked light (0 = not at all)
	int		guessLights	= 0;		// 1: put back light entities an old map's compile removed (the light
								// guesser) - for maps made before DevoJK; not in the settings hash,
								// so the game takes a bake made either way
};

// What the core needs from whoever runs it (the renderer or the compiler).
struct dgHost {
	// prints one line of text (already formatted, ends with a newline)
	void		(*print)( const char *text );
	// a clock in milliseconds, for timing messages
	int			(*milliseconds)( void );
	// loads an image as 8-bit RGBA, name without extension; true on success
	bool		(*loadImage)( const char *name, uint8_t **rgba, int *width, int *height );
	// frees an image returned by loadImage
	void		(*freeImage)( uint8_t *rgba );
	// the text of a shader right after its name (starting at its "{"), or NULL.
	// Must pick the same definition the game does when several exist.
	const char	*(*shaderText)( const char *shaderName );
	// optional: progress of the bake, 0..1 overall. Called only from the thread that
	// called DG_Bake, about ten times a second (force = a new step just started).
	void		(*progress)( const char *mapName, const char *stage, float overall, bool force );
	// optional: the size in bytes of a game file (path with extension, looked up the way
	// the game does: the last pk3 in alphabetical order wins), or -1 if there is none.
	// Lets a bake notice textures a texture pack replaced later (see DG_MaterialsChanged).
	long long	(*fileSize)( const char *path );
	// optional: the contents of a game file (path with extension, found the way the game
	// finds it): its length, with *data to free with freeFile, or -1 when there is none.
	// Lets the bake read the models the game places on the map (misc_model_static).
	int			(*readFile)( const char *path, uint8_t **data );
	void		(*freeFile)( uint8_t *data );
};

// Must be called once before anything else.
void		DG_SetHost( const dgHost *host );

// Direct light on the graphics card too (off by default). The light is the same; it
// is only faster on a strong dedicated GPU - on integrated graphics the processor's
// threads keep up better with the many short shadow rays.
void		DG_SetGpuDirect( bool on );

/*
Light sources. Call DG_ExtractLights once per map (the BSP file in memory, header
first). It finds lamp shaders, glowing lamps, the sun and light entities.
*/
void		DG_ExtractLights( const char *mapName, const uint8_t *bsp, const dgSettings &settings );

struct dgLightInfo {
	float	origin[3];
	float	color[3];		// brightest channel = 1
	float	photons;		// strength
	float	radius;			// reach
};
int			DG_NumLights( void );
void		DG_GetLight( int index, dgLightInfo &out );
bool		DG_GetSun( float dir[3], float color[3], float *intensity );	// false: no sun
const char	*DG_LightsMapName( void );

/*
The bake. DG_ChooseScale picks the real resolution (r_devoGI_scale limited by
what the GPU can hold, maxScale). The two hashes are the cache key: the BSP
itself, and the settings + version + the text of the map's shaders (call
DG_ExtractLights first).
*/
/*
A light fixture for real-time lighting: neighbouring glowing patches of one lamp
shader merged into one lamp, or a light entity. Its strength is already
calibrated and exposed, so a renderer reproduces the bake's direct light with

    light = rgb * cosR * cosE / max( distance^2, 16 )

where cosR is the angle at the lit surface, and cosE the angle at the lamp
(-dot( normal, toSurface ), or 1 for an omni light with a zero normal). A lamp
with halfU/halfV > 0 is a glowing rectangle (axisU and normal x axisU span it),
which is what makes its shadows soft. Past "reach" it is too weak to matter.
*/
struct dgFixture {
	float	origin[3];
	float	normal[3];		// facing of the glowing surface; 0 0 0 = shines everywhere
	float	axisU[3];		// the rectangle's first edge direction
	float	halfU, halfV;	// half the rectangle's size (0 = a point)
	float	rgb[3];			// calibrated strength per colour channel
	float	reach;			// distance where it stops mattering
	int32_t	shader;			// BSP shader index it comes from, -1 for a light entity
	int32_t	maskChannel;	// its channel (0-7) in the lamp shadow masks, -1: not in them
};

/*
Everything a renderer needs to light a map live instead of using the full bake:
direct light comes from the fixtures and the sun, bounce light from these
lightmaps (surfaces) and probes (models and players).
*/
struct dgLiveLighting {
	bool					relit = false;		// false: the map couldn't be relit, use the full bake
	// bounce light only, RGBA: RGB linear in lightmap units (same layout as the
	// lightmaps, at bouncePageSize pixels per page - bounce light is smooth), and
	// A = how much of the sun each spot sees (0..255), the sun's baked shadow
	int						bouncePageSize = 0;
	std::vector<uint8_t>	bounce;
	// a grid of light probes: bounce light arriving from 6 directions (an "ambient cube":
	// +X -X +Y -Y +Z -Z, RGB each, half floats). For a normal n the light is
	//   n.x^2 * cube[n.x > 0 ? +X : -X] + n.y^2 * cube[..Y] + n.z^2 * cube[..Z]
	float					probeOrigin[3] = { 0, 0, 0 };	// position of probe (0,0,0)
	float					probeSpacing = 64.0f;
	int						probeDims[3] = { 0, 0, 0 };		// probes along x, y, z (x fastest)
	std::vector<uint16_t>	probes;				// 18 half floats per probe
	std::vector<uint8_t>	probeValid;			// 0 = inside a wall (filled from neighbours)
	std::vector<uint8_t>	probeSun;			// how much of the sun each probe sees, 0..255
	std::vector<uint16_t>	probesDirect;		// the direct light (lamps, sun) the same way: 18 half floats
												// per probe; bounce + direct = all the light, for models
	std::vector<dgFixture>	fixtures;
	/*
	Lamp tiers (live bake): every lamp's diffuse light and soft shadows are baked into
	the live layer above (lampsBaked), so lamps never leak through walls or pop. A lamp
	drawn live then adds only what the bake can't: its highlights, kept out of
	shadow by lampMask - for every bounce-lightmap pixel (same layout as 'bounce'),
	how much of each of up to four lamps it sees, 0..255. Four channels per RGBA layer,
	as many layers as the map's lamps need (2 to maskLayersMax, see MaskLayers): all
	pages of layer 0 (channels 0-3) first, then all pages of layer 1 (channels 4-7), and
	so on. Each lamp's channel is dgFixture::maskChannel; channel 3 holds the contact
	shadows.
	*/
	bool					lampsBaked = false;
	std::vector<uint8_t>	lampMask;
	// the layers lampMask holds (0: none)
	int						MaskLayers() const {
		return bounce.empty() ? 0 : (int)( lampMask.size() / bounce.size() );
	}
	/*
	Low spec: where each lightmap pixel's direct light comes from (same layout as
	'bounce'). RGB: the direction towards the light (world space, 0..255 = -1..1),
	as long as the light is "one-sided" - 1 for a single lamp or the sun, shorter when
	lights from many sides mix; A: the direct light's share of the pixel's light. The
	renderer shades the normal map (and the height map's shadows) along it, so baked
	light shows the relief that live lamps show in high spec. Empty: none (older bakes).
	*/
	std::vector<uint8_t>	lightDir;
	static const int		maskLayersMin = 2;	// RGBA layers in lampMask (4 channels each): at least
	static const int		maskLayersMax = 4;	// and at most (15 lamp channels; every lamp gets one)
	bool					hasSun = false;
	float					sunDir[3] = { 0, 0, 1 };	// towards the sun
	float					sunRgb[3] = { 0, 0, 0 };	// calibrated: light = sunRgb * cosR when lit
};

/*
A surface that got its own spot in the lightmaps, on new pages added after the
BSP's own. Two reasons:
  - The original compiler lets surfaces whose old light came out identical share
    one spot (two stair steps, two bench ends). DevoGI lights every surface on
    its own, so each sharing surface (but one) moves.
  - Detail: a surface crossed by a sharp shadow edge, or a very thin face, gets
    2 or 4 times more lightmap pixels each way (scale), for crisp shadows.
A renderer applies these moves to the loaded BSP before it reads the surfaces
(DG_ApplyLightmapMoves): lightmap coordinate = old * scale + d / 128.
*/
struct dgLightmapMove {
	int32_t	surf;			// BSP surface number
	int32_t	page;			// its new lightmap page
	int32_t	dx, dy;			// added to its lightmap coordinates, in pixels of a 128x128 page
	int32_t	scale;			// 1, 2 or 4: more pixels for the same surface
};

// a fire's soft core (game units): its light eases off near the flame and reaches much
// further at the same brightness right by it (see the fires in DG_ExtractLights)
#define DG_FIRE_CORE	128.0f

struct dgResult {
	int						pageSize = 128;		// pixels per side of each lightmap page
	std::vector<uint8_t>	lightmaps;			// all pages, RGB: the BSP's pages, then any new ones
	std::vector<uint8_t>	vertexColors;		// RGBA per BSP draw vertex (may be empty)
	std::vector<uint8_t>	vertexLamps;		// RGB per BSP draw vertex of vertex-lit map models: their light
												// without the sun (light sources and bounce), for high spec (may be empty)
	std::vector<dgLightmapMove>	lightmapMoves;	// surfaces moved onto the new pages
	dgLiveLighting			live;				// the same lighting split for real-time use
	std::vector<uint8_t>	materials;			// what it was made from (see DG_MaterialsChanged)
};

// number of lightmap pages in a result (the BSP's own plus the new ones)
int			DG_NumPages( const dgResult &result );
// moves surfaces to their own lightmap spots (see dgLightmapMove), in a BSP loaded in memory
void		DG_ApplyLightmapMoves( uint8_t *bsp, const std::vector<dgLightmapMove> &moves );
// gives faceted round walls smooth normals (as the bake shades them), in a BSP loaded in memory
void		DG_SmoothMapNormals( uint8_t *bsp );

int			DG_ChooseScale( const dgSettings &settings, int maxScale );
uint64_t	DG_BspHash( const uint8_t *bsp );
uint64_t	DG_SettingsHash( const dgSettings &settings, int scale );
// the key of an EQ bake (extreme quality, for shipping): the game takes such a file
// whatever its own quality settings, at the file's resolution if the GPU can hold it
uint64_t	DG_ExtremeSettingsHash( const dgSettings &settings );
// the largest lightmap scale this GPU can hold (128 * scale pixels a page), for EQ bakes
void		DG_SetMaxScale( int maxScale );
bool		DG_Bake( const char *mapName, const uint8_t *bsp, const dgSettings &settings, int scale, dgResult &result );

/*
The engine's tokenizer (COM_ParseExt): skips spaces and comments, handles quoted
strings, and with allowLineBreaks = false stops at the end of a line (empty token).
For hosts that index shader scripts themselves, so they split them exactly like the
game does. Returns a buffer that is reused by the next call on the same thread.
*/
const char	*DG_ParseToken( const char **text, bool allowLineBreaks );

/*
The bake file (<map>_HI_GI.DAT / _LO_GI.DAT): a small header, the lightmap pages, the vertex colours,
then tagged sections with the live-lighting split (bounce lightmaps, probes, lamps).
DG_ReadCache only accepts a file made for exactly this BSP, settings and size.
*/
std::vector<uint8_t>	DG_WriteCache( uint64_t bspHash, uint64_t settingsHash, const dgResult &result );
bool					DG_ReadCache( const uint8_t *data, size_t length, const uint8_t *bsp,
							uint64_t bspHash, uint64_t settingsHash, int scale, dgResult &result );

// A quick look at just the start of a bake file: was it made by this version, for
// this map and these settings? Lets a host check a file without reading all of it.
size_t					DG_CacheHeaderSize( void );

// A clearly coloured lamp (red, blue, green...), not a white or warm-white one. High
// spec draws these live in full - the bake leaves their direct light out of the live
// layer and gives them mask channels first - instead of baking them like white lamps.
bool					DG_FixtureColored( const dgFixture &fx );
bool					DG_CacheHeaderMatches( const uint8_t *head, size_t length, uint64_t bspHash, uint64_t settingsHash );

/*
Textures and shaders. A bake remembers what it was made from: the text of every
shader the map uses and every image file it read (by name and size, see
dgHost::fileStamp), in the file's "MATS" section. When a texture pack later replaces
some of them (a zzz_something.pk3), the bake still loads - the settings did not change -
but DG_MaterialsChanged tells, after DG_ExtractLights for the same map, so the host can
offer to bake again. Files made before this existed have no such section: never changed.
DG_CacheSectionsOffset: where the tagged sections start, from the file's header
(0 if it is not a bake file header), for hosts that read only parts of a file.
*/
bool					DG_MaterialsChanged( const uint8_t *mats, size_t length );
// While on, DG_ReadCache and DG_CacheHeaderMatches ignore the settings in the file's key
// (map version, file version and resolution must still fit): to keep using a bake
// whose settings or shaders changed, when the player chooses not to bake again.
void					DG_SetAcceptAnySettings( bool on );
size_t					DG_CacheSectionsOffset( const uint8_t *head, size_t length );
