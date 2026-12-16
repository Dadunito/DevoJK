/*
===========================================================================
DevoJK - DevoGI and DevoLights, the renderer side
Baked global illumination and relighting for Jedi Academy maps

Hello! The bake itself lives in devogi_core.cpp, which knows nothing about
the game: the very same file is also built into the DevoQ3Map2 compiler, so
mappers and players can bake a map ahead of time ("-devogi") and get a
bake file that the game accepts as if it had baked it itself.

This file is the glue between that core and the renderer:

  - the r_devoGI_* and r_devoLights_* settings (cvars), turned into the
    core's dgSettings,
  - the "host": printing to the console, loading images with the
    renderer's own loader, finding shader text the way the renderer does,
    and drawing the progress screen while a map bakes,
  - the bake file maps/<name>_HI_GI.DAT / _LO_GI.DAT: read it if it matches, otherwise
    bake and write it,
  - copying the new vertex colours into the map data,
  - the live light preview (r_devoLights 1) and the "devolights" command.

See tr_local.h for where the renderer calls into this file.

This file is part of DevoJK by Devoted, licensed under GPLv2.
===========================================================================
*/

#include "tr_local.h"
#include "devogi_core.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

/*
===========================================================================
Settings (cvars)

All r_devoGI_* settings marked LATCH take effect on the next map load; any
change makes that map bake again, because the settings are part of the
cache key. DevoQ3Map2's -devogi options have the same names and defaults.
===========================================================================
*/

static cvar_t *r_devoGI;
static cvar_t *r_devoGI_rays;
static cvar_t *r_devoGI_bounces;
static cvar_t *r_devoGI_intensity;
static cvar_t *r_devoGI_sky;
static cvar_t *r_devoGI_entityLights;
static cvar_t *r_devoGI_threads;
static cvar_t *r_devoGI_rebuild;
static cvar_t *r_devoGI_ao;
static cvar_t *r_devoGI_aoDirect;
static cvar_t *r_devoGI_aoDistance;
static cvar_t *r_devoGI_saturation;
static cvar_t *r_devoGI_scale;
static cvar_t *r_devoGI_relight;
static cvar_t *r_devoGI_exposure;
static cvar_t *r_devoGI_progress;
static cvar_t *r_devoGI_sheen;
static cvar_t *r_devoGI_aa;
static cvar_t *r_devoLights_glow;
static cvar_t *r_devoLights;
static cvar_t *r_devoLights_max;
static cvar_t *r_devoLights_intensity;
static cvar_t *r_devoLights_range;
static cvar_t *r_devoGI_live;
static cvar_t *r_devoGI_debugSkip;
static cvar_t *r_devoGI_gpu;
static cvar_t *r_devoGI_liveBounces;
static cvar_t *r_devoGI_liveSky;
static cvar_t *r_devoGI_sunShadow;
static cvar_t *r_devoGI_movers;
static cvar_t *r_devoGI_sunStrength;
static cvar_t *r_devoGI_lowShadows;
static cvar_t *r_devoGI_sunShadowSize;
static cvar_t *r_devoGI_sunShadowRange;
static cvar_t *r_devoGI_sunShadowRangeFar;
static cvar_t *r_devoGI_sunShadowFar;
static cvar_t *r_devoGI_lampShadows;
static cvar_t *r_devoGI_lampBoost;
static cvar_t *r_devoGI_guessLights;
static cvar_t *r_devoGI_normalMaps;
static cvar_t *r_devoGI_prebake;
static cvar_t *r_devoGI_prebakeSet;
static cvar_t *r_devoGI_lampShadowSize;
static cvar_t *r_devoGI_lampShadowRange;
static cvar_t *r_devoGI_itemShadowRange;

void R_DevoGI_Register( void )
{
	r_devoGI				= ri.Cvar_Get( "r_devoGI",				"1",	CVAR_ARCHIVE | CVAR_LATCH, "Baked global illumination: maps get new lighting on their first load, saved in maps/<name>_HI_GI.DAT / _LO_GI.DAT\n 0: off\n 1: on" );
	r_devoGI_scale			= ri.Cvar_Get( "r_devoGI_scale",		"12",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI lightmap resolution multiplier (1 to 16, the same for every surface). Higher gives sharper shadows and corners but bakes slower and uses more memory" );
	r_devoGI_rays			= ri.Cvar_Get( "r_devoGI_rays",			"128",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI rays per bounce-light sample (8-1024). More is smoother but bakes slower" );
	r_devoGI_bounces		= ri.Cvar_Get( "r_devoGI_bounces",		"16",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI light bounces (1-16)" );
	r_devoGI_aa				= ri.Cvar_Get( "r_devoGI_aa",			"2.0",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI shadow anti-aliasing: width of the area each texel's shadow samples come from, in texels (0.5 = sharp, 2 = smooth, up to 4)" );
	r_devoGI_sheen			= ri.Cvar_Get( "r_devoGI_sheen",		"0.12",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI baked sheen: every surface faintly picks up the faces right in front of it, like a slightly glossy finish (0 = off, up to 0.5)" );
	r_devoGI_intensity		= ri.Cvar_Get( "r_devoGI_intensity",	"1.0",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI bounce light strength" );
	r_devoGI_exposure		= ri.Cvar_Get( "r_devoGI_exposure",		"1.0",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI overall brightness (1 = match the original map's brightness)" );
	r_devoGI_sky			= ri.Cvar_Get( "r_devoGI_sky",			"0.5",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI soft ambient light from visible sky (0 = none)" );
	r_devoGI_saturation		= ri.Cvar_Get( "r_devoGI_saturation",	"1.6",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI colour bleeding strength: saturation of light reflected off surfaces (1 = texture average colour)" );
	r_devoGI_ao				= ri.Cvar_Get( "r_devoGI_ao",			"1.6",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI ambient occlusion on bounce light: keeps corners and crevices dark (0 = off, 2 = full)" );
	r_devoGI_aoDistance		= ri.Cvar_Get( "r_devoGI_aoDistance",	"256",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI ambient occlusion range in game units (wider = softer)" );
	r_devoGI_aoDirect		= ri.Cvar_Get( "r_devoGI_aoDirect",		"0.15",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI contact darkening of the old lightmap, only used when a map cannot be relit (0 = off, 1 = full)" );
	r_devoGI_relight		= ri.Cvar_Get( "r_devoGI_relight",		"1",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI: trace the direct light again from the map's own lights, with soft shadows, replacing the old lightmap (only its brightness is used as a reference)\n 0: keep the old lightmap's direct light" );
	r_devoGI_entityLights	= ri.Cvar_Get( "r_devoGI_entityLights",	"1",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI uses light entities kept in the BSP as light sources" );
	r_devoGI_threads		= ri.Cvar_Get( "r_devoGI_threads",		"0",	CVAR_ARCHIVE, "DevoGI bake threads (0 = all CPU cores)" );
	r_devoGI_progress		= ri.Cvar_Get( "r_devoGI_progress",		"1",	CVAR_ARCHIVE, "DevoGI: show a progress screen with a percentage while a map bakes" );
	r_devoGI_live			= ri.Cvar_Get( "r_devoGI_live",			"1",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI performance mode\n 0: low spec - everything baked, fastest\n 1: high spec - live sun and light sources with real-time shadows, only bounce light is baked" );
	r_devoGI_prebake		= ri.Cvar_Get( "r_devoGI_prebake",		"1",	CVAR_ARCHIVE, "DevoGI: bake a map's lighting in the game when it has none yet (0 = never bake in the game, use the Precompile tool; maps without a baked file keep their original lighting)" );
	r_devoGI_prebakeSet		= ri.Cvar_Get( "r_devoGI_prebakeSet",	"0",	CVAR_ARCHIVE, "DevoGI: which versions to bake when a map loads\n 0: only the one the current performance mode needs\n 1: high spec too\n 2: low spec too\n 3: both, so switching mode never waits" );
	r_devoGI_movers			= ri.Cvar_Get( "r_devoGI_movers",		"1",	CVAR_ARCHIVE, "Lifts, doors, trains and other moving parts of the map are lit like the map itself: material maps, the live sun and lamps, and players' shadows on them (0 = only their texture and lightmap, as before)" );
	r_devoGI_sunShadow		= ri.Cvar_Get( "r_devoGI_sunShadow",	"1",	CVAR_ARCHIVE, "DevoGI live lighting: real-time sun shadows from everything, players and moving objects included (0 = only the baked sun shadows)" );
	r_devoGI_sunStrength	= ri.Cvar_Get( "r_devoGI_sunStrength",	"1",	CVAR_ARCHIVE, "DevoGI live lighting (high spec): strength of the live sun, 1 = as baked (no rebake needed)" );
	r_devoGI_lowShadows		= ri.Cvar_Get( "r_devoGI_lowShadows",	"1",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI low spec: characters cast soft real-time shadows from the sun and from light sources close by; everything else stays baked (0 = off)" );
	r_devoGI_sunShadowSize	= ri.Cvar_Get( "r_devoGI_sunShadowSize",	"2048",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI live lighting: sun shadow map resolution (1024, 2048 or 4096 - sharper but slower)" );
	r_devoGI_sunShadowRange	= ri.Cvar_Get( "r_devoGI_sunShadowRange",	"1382",	CVAR_ARCHIVE, "DevoGI live lighting: reach of the sharp sun shadow map around the player, in game units (256-2048; the coarser one takes over further away)" );
	r_devoGI_sunShadowRangeFar = ri.Cvar_Get( "r_devoGI_sunShadowRangeFar", "4096", CVAR_ARCHIVE, "DevoGI live lighting: reach of the second, coarser sun shadow map, in game units (up to 8192; beyond it the baked shadows take over)" );
	r_devoGI_sunShadowFar	= ri.Cvar_Get( "r_devoGI_sunShadowFar",	"0",	CVAR_ARCHIVE, "DevoGI live lighting: distant live sun shadows - a second, coarser live sun shadow map beyond the sharp one\n 0: off - beyond the sharp live shadows around the player (r_devoGI_sunShadowRange) only the baked sun shadows (one sun view less per frame)\n 1: on, live out to r_devoGI_sunShadowRangeFar" );
	r_devoGI_lampBoost		= ri.Cvar_Get( "r_devoGI_lampBoost",	"1.5",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI: how much brighter than the original map the light sources are (1 = the same, 1.5 = half again, up to 4); their reach grows with it. Needs a rebake" );
	r_devoGI_guessLights	= ri.Cvar_Get( "r_devoGI_guessLights",	"1",	CVAR_ARCHIVE, "DevoGI in-game bake: the light guesser - 1-2 big, dim filler lights per room where the map came out clearly darker than the original (light entities the old compile removed; never where the sun or sky is seen). 0 = off. Takes effect on the next bake (the external Precompile tool keeps it off unless ticked)" );
	r_devoGI_normalMaps		= ri.Cvar_Get( "r_devoGI_normalMaps",	"1",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI: how strongly the surfaces' normal maps (.mtr normalMap, or a texture's _n / _nh twin) shape the baked light (0 = not at all, 1 = like the live light). Needs a rebake" );
	r_devoGI_lampShadows	= ri.Cvar_Get( "r_devoGI_lampShadows",	"4",	CVAR_ARCHIVE, "DevoGI live lighting: how many light sources right by the player (the map's lights, sabers, blaster bolts) throw the shadows of moving things - players, weapons, doors (0 = none, up to 4)" );
	r_devoGI_lampShadowSize	= ri.Cvar_Get( "r_devoGI_lampShadowSize",	"512",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI live lighting: resolution of each near-light shadow view (256, 512 or 1024)" );
	r_devoGI_lampShadowRange = ri.Cvar_Get( "r_devoGI_lampShadowRange", "4096", CVAR_ARCHIVE, "DevoGI live lighting: lights closer to the camera than this (game units) may throw moving things' shadows" );
	r_devoGI_itemShadowRange = ri.Cvar_Get( "r_devoGI_itemShadowRange", "3072", CVAR_ARCHIVE, "DevoGI live lighting: pickup items (weapons, medpacks, ammo, shields) throw shadows from lights up to this far from the camera, further than anything else (game units)" );
	r_devoGI_liveBounces	= ri.Cvar_Get( "r_devoGI_liveBounces",	"24",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI: light bounces of the bounce-only light that live lighting (r_devoGI_live 1) uses (1-32); the full bake keeps r_devoGI_bounces" );
	r_devoGI_liveSky		= ri.Cvar_Get( "r_devoGI_liveSky",		"6",	CVAR_ARCHIVE | CVAR_LATCH, "DevoGI: sky light in the live layer (r_devoGI_live 1), times r_devoGI_sky: with no sun baked in, the sky all around lights the shade" );
	r_devoGI_debugSkip		= ri.Cvar_Get( "r_devoGI_debugSkip",	"0",	CVAR_TEMP, "DevoGI test switch: leave out parts of the per-pixel lighting to see what they cost (add up)\n 1: live lights and shadows\n 2: parallax and height shadows\n 4: reflections (cubemaps)\n 8: high spec: everything as beyond the circle\n 16: low spec's baked light direction\n 32: the light list (lamps, sabers)\n 64: the sun\n 128: live light on everything but map surfaces (models, players)\n 256: lamps' height shadows\n 512: glowing rectangles as points\n 1024: lamps' highlights\n 2048: the distance slices of the light lists\n 4096: the mask-channel light lists\n 8192: lamps facing away still worked out\n 16384: every lamp stops right after the mask check\n 32768: every lamp in reach stops before its light is worked out\n 65536: show how many lamps each spot works through (blue 8, green 16, yellow 32, red 64)" );
	r_devoGI_gpu			= ri.Cvar_Get( "r_devoGI_gpu",			"1",	CVAR_ARCHIVE, "DevoGI: trace the bake's rays on the graphics card (much faster, same result; falls back to the CPU when it can't)" );
	r_devoGI_rebuild		= ri.Cvar_Get( "r_devoGI_rebuild",		"0",	CVAR_TEMP, "Set to 1 to force DevoGI to bake the next map that loads again" );
	r_devoLights_glow		= ri.Cvar_Get( "r_devoLights_glow",		"4000",	CVAR_ARCHIVE | CVAR_LATCH, "DevoLights: starting strength of glowing light-source textures without q3map_surfacelight (the bake then matches each lamp type to the original map); 0 = they give no light" );
	r_devoLights			= ri.Cvar_Get( "r_devoLights",			"0",	CVAR_ARCHIVE, "DevoLights: preview the map's own lights as live dynamic lights (no shadows yet)\n 0: off\n 1: on" );
	r_devoLights_max		= ri.Cvar_Get( "r_devoLights_max",		"48",	CVAR_ARCHIVE, "DevoLights preview: most map lights used per frame (the nearest and brightest visible ones)" );
	r_devoLights_intensity	= ri.Cvar_Get( "r_devoLights_intensity","1.0",	CVAR_ARCHIVE, "DevoLights preview: brightness of map lights" );
	r_devoLights_range		= ri.Cvar_Get( "r_devoLights_range",	"1.0",	CVAR_ARCHIVE, "DevoLights preview: reach of map lights" );
}

// the cvars as the core's settings (one place, so nothing can be forgotten)
static dgSettings R_DevoGI_Settings( void )
{
	dgSettings s;
	s.scale			= r_devoGI_scale->integer;
	s.rays			= r_devoGI_rays->integer;
	s.bounces		= r_devoGI_bounces->integer;
	s.aa			= r_devoGI_aa->value;
	s.sheen			= r_devoGI_sheen->value;
	s.intensity		= r_devoGI_intensity->value;
	s.exposure		= r_devoGI_exposure->value;
	s.sky			= r_devoGI_sky->value;
	s.saturation	= r_devoGI_saturation->value;
	s.ao			= r_devoGI_ao->value;
	s.aoDistance	= r_devoGI_aoDistance->value;
	s.aoDirect		= r_devoGI_aoDirect->value;
	s.glow			= r_devoLights_glow->value;
	s.relight		= r_devoGI_relight->integer;
	s.entityLights	= r_devoGI_entityLights->integer;
	s.threads		= r_devoGI_threads->integer;
	s.gpu			= r_devoGI_gpu->integer;
	s.liveBounces	= r_devoGI_liveBounces->integer;
	s.liveSky		= r_devoGI_liveSky->value;
	s.lampBoost		= r_devoGI_lampBoost->value;
	s.normalMaps	= r_devoGI_normalMaps->value;
	s.guessLights	= r_devoGI_guessLights->integer ? 1 : 0;
	s.liveOnly		= r_devoGI_live->integer ? 1 : 0;	// live lighting needs only the live layer
	return s;
}

/*
===========================================================================
The host: what the core gets from the renderer
===========================================================================
*/

static void Host_Print( const char *text ) {
	ri.Printf( PRINT_ALL, "%s", text );
}

static int Host_Milliseconds( void ) {
	return ri.Milliseconds();
}

// the renderer's own image loader: same files, same search order as the game uses
static bool Host_LoadImage( const char *name, uint8_t **rgba, int *width, int *height ) {
	byte *pic = NULL;
	int w = 0, h = 0;
	R_LoadImage( name, &pic, &w, &h );
	if ( !pic || w <= 0 || h <= 0 ) {
		if ( pic )
			Z_Free( pic );
		return false;
	}
	*rgba = pic;
	*width = w;
	*height = h;
	return true;
}

static void Host_FreeImage( uint8_t *rgba ) {
	Z_Free( rgba );
}

static const char *Host_ShaderText( const char *shaderName ) {
	return R_DevoGI_FindShaderText( shaderName );	// tr_shader.cpp
}

/*
The progress screen. The bake runs inside map loading, which would otherwise
freeze the screen, so the core calls this from the main thread about ten times
a second while its worker threads do the work: map name, current step, and a
bar with the overall percentage.
*/
static int gi_progressFont;

static void Host_Progress( const char *mapName, const char *stage, float overall, bool force ) {
	if ( !r_devoGI_progress->integer || !tr.registered || !tr.whiteShader )
		return;
	if ( !gi_progressFont )
		gi_progressFont = RE_RegisterFont( "ocr_a" );

	// a plain 640x480 virtual screen, like the game's own menus
	RE_BeginFrame( STEREO_CENTER );
	const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	const float frame[4] = { 0.35f, 0.35f, 0.4f, 1.0f };
	const float fill[4] = { 0.95f, 0.75f, 0.35f, 1.0f };
	const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	const float grey[4] = { 0.7f, 0.7f, 0.7f, 1.0f };
	const qhandle_t white_h = tr.whiteShader->index;

	RE_SetColor( black );
	RE_StretchPic( 0, 0, 640, 480, 0, 0, 1, 1, white_h );
	RE_SetColor( frame );
	RE_StretchPic( 118, 238, 404, 20, 0, 0, 1, 1, white_h );
	RE_SetColor( black );
	RE_StretchPic( 120, 240, 400, 16, 0, 0, 1, 1, white_h );
	RE_SetColor( fill );
	RE_StretchPic( 120, 240, 400.0f * overall, 16, 0, 0, 1, 1, white_h );
	RE_SetColor( NULL );

	if ( gi_progressFont ) {
		RE_Font_DrawString( 120, 196, va( "Baking lighting: %s", mapName ), white, gi_progressFont, -1, 1.0f );
		RE_Font_DrawString( 120, 216, va( "%s", stage ), grey, gi_progressFont, -1, 0.8f );
		RE_Font_DrawString( 480, 216, va( "%3d%%", (int)( overall * 100.0f ) ), white, gi_progressFont, -1, 0.8f );
		RE_Font_DrawString( 120, 268, "First load only - the result is saved for next time.", grey, gi_progressFont, -1, 0.6f );
	}

	int frontEnd = 0, backEnd = 0;
	RE_EndFrame( &frontEnd, &backEnd );
}

// the size of a game file, found the way the game finds it (-1: there is none)
static long long Host_FileSize( const char *path ) {
	return (long long)ri.FS_ReadFile( path, NULL );
}

// a game file's contents (the lamp models the map places, see gi_model_lamps)
static int Host_ReadFile( const char *path, uint8_t **data ) {
	void *buffer = NULL;
	const long len = ri.FS_ReadFile( path, &buffer );
	if ( len <= 0 || !buffer ) {
		if ( buffer )
			ri.FS_FreeFile( buffer );
		*data = NULL;
		return -1;
	}
	*data = (uint8_t *)buffer;
	return (int)len;
}

static void Host_FreeFile( uint8_t *data ) {
	if ( data )
		ri.FS_FreeFile( data );
}

static const dgHost gi_host = {
	Host_Print, Host_Milliseconds, Host_LoadImage, Host_FreeImage, Host_ShaderText, Host_Progress, Host_FileSize,
	Host_ReadFile, Host_FreeFile
};

#ifdef _WIN32
#pragma comment( lib, "user32.lib" )	// MessageBoxA (windows.h comes with the renderer's headers)
#endif

/*
The map's bake still fits the map and its detail, but a texture pack changed some of
its textures or shaders since (or the lighting settings changed): ask whether to bake
it again rather than throwing a long bake away. The question is drawn on the same
loading screen as the bake's progress (no window of its own, which a full-screen game
would hide), and answered with the keyboard: Y bakes again, N keeps the old bake
(Escape would stop the map from loading, so it is not one of the answers). Without an answer it keeps the old bake after half a minute. The answer
No holds for the rest of the session (the map loads with its old bake).
*/
static std::vector<std::string> gi_keepOldBake;

#ifdef _WIN32
// is the game's own window the one in front (so key presses are meant for it)?
static bool R_DevoGI_GameHasFocus( void ) {
	DWORD pid = 0;
	GetWindowThreadProcessId( GetForegroundWindow(), &pid );
	return pid == GetCurrentProcessId();
}
#endif

static bool R_DevoGI_AskRebake( const char *mapName, const char *question ) {
	for ( const std::string &m : gi_keepOldBake )
		if ( !Q_stricmp( m.c_str(), mapName ) )
			return false;
	// the answer No also survives vid_restart (which reloads the renderer): the maps
	// are listed in a setting that lasts until the game is closed
	cvar_t *kept = ri.Cvar_Get( "r_devoGI_keptBakes", "", CVAR_TEMP, "DevoGI: maps whose old bake the player chose to keep this session" );
	const std::string keptList = std::string( ";" ) + kept->string + ";";
	if ( keptList.find( std::string( ";" ) + mapName + ";" ) != std::string::npos )
		return false;
	bool yes = false;
#ifdef _WIN32
	if ( tr.registered && tr.whiteShader ) {
		if ( !gi_progressFont )
			gi_progressFont = RE_RegisterFont( "ocr_a" );
		const int timeoutMs = 30000;
		const int start = ri.Milliseconds();
		bool armed = false;		// keys still held from before don't count
		int answer = -1;
		while ( answer < 0 ) {
			const int left = timeoutMs - ( ri.Milliseconds() - start );
			if ( left <= 0 ) {
				answer = 0;
				break;
			}

			// a plain 640x480 virtual screen, like the progress screen
			RE_BeginFrame( STEREO_CENTER );
			const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			const float frame[4] = { 0.35f, 0.35f, 0.4f, 1.0f };
			const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			const float grey[4] = { 0.7f, 0.7f, 0.7f, 1.0f };
			const float gold[4] = { 0.95f, 0.75f, 0.35f, 1.0f };
			const qhandle_t white_h = tr.whiteShader->index;
			RE_SetColor( black );
			RE_StretchPic( 0, 0, 640, 480, 0, 0, 1, 1, white_h );
			RE_SetColor( frame );
			RE_StretchPic( 100, 170, 440, 2, 0, 0, 1, 1, white_h );
			RE_StretchPic( 100, 310, 440, 2, 0, 0, 1, 1, white_h );
			RE_SetColor( NULL );
			if ( gi_progressFont ) {
				RE_Font_DrawString( 110, 182, va( "Lighting: %s", mapName ), grey, gi_progressFont, -1, 0.8f );
				RE_Font_DrawString( 110, 206, question, white, gi_progressFont, -1, 0.8f );
				RE_Font_DrawString( 110, 240, "Y:  bake the lighting again now (this takes a while)", gold, gi_progressFont, -1, 0.7f );
				RE_Font_DrawString( 110, 262, "N:  keep the existing lighting for now", gold, gi_progressFont, -1, 0.7f );
				RE_Font_DrawString( 110, 290, va( "Keeping the existing lighting in %d s", ( left + 999 ) / 1000 ), grey, gi_progressFont, -1, 0.6f );
			}
			int frontEnd = 0, backEnd = 0;
			RE_EndFrame( &frontEnd, &backEnd );

			// keep the window responsive while the game waits here
			MSG msg;
			PeekMessageA( &msg, NULL, 0, 0, PM_NOREMOVE );

			const bool focus = R_DevoGI_GameHasFocus();
			const bool keyYes = focus && ( GetAsyncKeyState( 'Y' ) & 0x8000 );
			const bool keyNo = focus && ( GetAsyncKeyState( 'N' ) & 0x8000 );
			if ( !armed ) {
				armed = !keyYes && !keyNo;
			} else if ( keyYes ) {
				answer = 1;
			} else if ( keyNo ) {
				answer = 0;
			}
			Sleep( 16 );
		}
		// the map goes on loading (or starts baking) after this, and the game's loading
		// screen only comes back once the renderer is done with the map. Until then the
		// screen looks like that loading screen: the map's own picture (its levelshot)
		// with "Loading" on it - no black screen in between
		const char *shotName = !Q_stricmpn( mapName, "maps/", 5 ) ? mapName + 5 : mapName;
		const qhandle_t levelshot = RE_RegisterShaderNoMip( va( "levelshots/%s", shotName ) );
		const bool haveShot = levelshot && levelshot != tr.defaultShader->index;
		for ( int frame = 0; frame < 2; frame++ ) {		// both swap-chain images
			RE_BeginFrame( STEREO_CENTER );
			const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
			const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			if ( haveShot ) {
				RE_SetColor( NULL );
				RE_StretchPic( 0, 0, 640, 480, 0, 0, 1, 1, levelshot );
			} else {
				RE_SetColor( black );
				RE_StretchPic( 0, 0, 640, 480, 0, 0, 1, 1, tr.whiteShader->index );
				RE_SetColor( NULL );
			}
			if ( gi_progressFont )
				RE_Font_DrawString( 270, 440, "Loading", white, gi_progressFont, -1, 1.0f );
			int frontEnd = 0, backEnd = 0;
			RE_EndFrame( &frontEnd, &backEnd );
		}
		// the answer's key press must not reach the game afterwards
		while ( ( GetAsyncKeyState( 'Y' ) | GetAsyncKeyState( 'N' ) ) & 0x8000 )
			Sleep( 10 );
		MSG msg;
		while ( PeekMessageA( &msg, NULL, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE ) )
			;
		yes = answer == 1;
	}
#endif
	if ( !yes ) {
		gi_keepOldBake.push_back( mapName );
		ri.Cvar_Set( "r_devoGI_keptBakes", va( "%s%s%s", kept->string, kept->string[0] ? ";" : "", mapName ) );
	}
	return yes;
}

/*
===========================================================================
R_DevoGI_Process - called from R_LoadLightmaps

Returns a Z_Malloc'd lightmap lump in the BSP's page layout but with pages
of *outPageSize (128 * scale) pixels, or NULL to keep the original
lightmaps. maxScale is the largest page growth the GPU can hold.

Bake files maps/<name>_HI_GI.DAT (high spec) and maps/<name>_LO_GI.DAT (low spec),
in the home path or shipped next to the map:
the BSP hash covers every lump, the settings hash covers the bake version,
every setting and the text of the map's shaders. If either differs, or the
file is missing, the map is baked again and the file rewritten.
===========================================================================
*/

/*
Bakes over 2 GB. The engine's file functions count bytes in a 32-bit number, so a file
that big (a large map at scale 12 with four layers of lamp masks, mp/ffa5) has no size
for them: it looked missing, the map was baked all over again, and saving that bake
emptied the old file and then wrote nothing. Files of that size are read and written
here directly; every other one still goes through the engine, pk3 files included.
*/

#ifndef _WIN32
	#define _fseeki64 fseeko	// (64-bit there as it is)
	#define _ftelli64 ftello
#endif

// the path on disk of a loose file over 2 GB, "" when the engine can handle the file: the
// first one found in the engine's own order (mod folder, base mod, base; home path first)
static std::string R_DevoGI_BigFile( const char *name, long long *size = NULL ) {
	char mod[MAX_QPATH], baseMod[MAX_QPATH];
	ri.Cvar_VariableStringBuffer( "fs_game", mod, sizeof( mod ) );
	ri.Cvar_VariableStringBuffer( "fs_basegame", baseMod, sizeof( baseMod ) );
	const char *dirs[] = { mod, baseMod, "base" };
	const char *roots[] = { "fs_homepath", "fs_basepath", "fs_cdpath" };
	for ( const char *dir : dirs ) {
		if ( !dir[0] )
			continue;
		for ( const char *rootVar : roots ) {
			char root[MAX_OSPATH];
			ri.Cvar_VariableStringBuffer( rootVar, root, sizeof( root ) );
			if ( !root[0] )
				continue;
			const std::string path = std::string( root ) + "/" + dir + "/" + name;
			FILE *f = fopen( path.c_str(), "rb" );
			if ( !f )
				continue;
			_fseeki64( f, 0, SEEK_END );
			const long long bytes = _ftelli64( f );
			fclose( f );
			if ( size )
				*size = bytes;
			return bytes > INT_MAX ? path : std::string();
		}
	}
	return std::string();
}

static bool R_DevoGI_BakeExists( const char *name ) {
	return !R_DevoGI_BigFile( name ).empty() || ri.FS_ReadFile( name, NULL ) > 0;
}

// a bake file in memory, whatever its size; freed with the object. data NULL: no such file
struct giBakeFile {
	byte	*data = NULL;
	size_t	size = 0;

	explicit giBakeFile( const char *name ) {
		long long bytes = 0;
		const std::string big = R_DevoGI_BigFile( name, &bytes );
		if ( big.empty() ) {
			void *buffer = NULL;
			const long len = ri.FS_ReadFile( name, &buffer );
			data = (byte *)buffer;
			size = len > 0 ? (size_t)len : 0;
			return;
		}
		own = true;
		FILE *f = fopen( big.c_str(), "rb" );
		data = (byte *)malloc( (size_t)bytes );
		if ( f && data && fread( data, 1, (size_t)bytes, f ) == (size_t)bytes ) {
			size = (size_t)bytes;
		} else {
			ri.Printf( PRINT_WARNING, "DevoGI: couldn't read %s (%lld MB; enough free memory?)\n", name, bytes / ( 1024 * 1024 ) );
			free( data );
			data = NULL;
		}
		if ( f )
			fclose( f );
	}
	~giBakeFile() { Free(); }
	void Free( void ) {
		if ( data && own )
			free( data );
		else if ( data )
			ri.FS_FreeFile( data );
		data = NULL;
		size = 0;
	}
	giBakeFile( const giBakeFile & ) = delete;
	giBakeFile &operator=( const giBakeFile & ) = delete;

private:
	bool	own = false;	// from malloc, not the engine
};

// saves a bake where the engine saves its files (home path, the current mod's folder). A big
// one goes into a file next to it first, so an old bake is only replaced by a complete one
static void R_DevoGI_SaveBake( const char *name, const std::vector<byte> &file ) {
	if ( file.size() <= INT_MAX ) {
		ri.FS_WriteFile( name, file.data(), (int)file.size() );
		ri.Printf( PRINT_ALL, "DevoGI: saved %s\n", name );
		return;
	}
	char root[MAX_OSPATH], mod[MAX_QPATH];
	ri.Cvar_VariableStringBuffer( "fs_homepath", root, sizeof( root ) );
	ri.Cvar_VariableStringBuffer( "fs_game", mod, sizeof( mod ) );
	if ( !mod[0] )
		ri.Cvar_VariableStringBuffer( "fs_basegame", mod, sizeof( mod ) );
	if ( !mod[0] )
		Q_strncpyz( mod, "base", sizeof( mod ) );
	const std::string temp = std::string( name ) + ".part";
	const std::string path = std::string( root ) + "/" + mod + "/" + name, tempPath = path + ".part";
	ri.FS_WriteFile( temp.c_str(), "", 1 );		// (the engine makes the folders)
	FILE *f = fopen( tempPath.c_str(), "wb" );
	bool ok = f && fwrite( file.data(), 1, file.size(), f ) == file.size();
	if ( f )
		ok = fclose( f ) == 0 && ok;
	if ( ok ) {
		remove( path.c_str() );
		ok = rename( tempPath.c_str(), path.c_str() ) == 0;
	} else {
		remove( tempPath.c_str() );
	}
	ri.Printf( ok ? PRINT_ALL : PRINT_WARNING, ok ? "DevoGI: saved %s\n" : "DevoGI: couldn't save %s (disk full?)\n", name );
}

/*
The bake file of a map: <map>_HI_GI.DAT for high spec (r_devoGI_live 1), <map>_LO_GI.DAT
for low spec. forReading also finds a bake saved under the old names (<map>.live.devogi,
<map>.devogi) when there is no file with the new name; new bakes are always saved under
the new names.
*/
static void R_DevoGI_BakeName( const char *base, bool live, char *out, int size, bool forReading ) {
	Com_sprintf( out, size, live ? "%s_HI_GI.DAT" : "%s_LO_GI.DAT", base );
	if ( forReading && !R_DevoGI_BakeExists( out ) ) {
		char old[MAX_QPATH];
		Com_sprintf( old, sizeof( old ), live ? "%s.live.devogi" : "%s.devogi", base );
		if ( R_DevoGI_BakeExists( old ) )
			Q_strncpyz( out, old, size );
	}
}

// new vertex colours, from the bake or the cache, until R_DevoGI_PatchVertexColors
static std::vector<byte> gi_vertexColors;
// the baked light of vertex-lit map models without the sun (RGB per draw vertex, see
// dgResult::vertexLamps), until R_DevoGI_PatchVertexColors; and whether high spec uses it
static std::vector<byte> gi_vertexLamps;
static bool gi_vertexLampsBaked;
// surfaces that get their own lightmap spot, also applied in R_DevoGI_PatchVertexColors
static std::vector<dgLightmapMove> gi_lightmapMoves;
// DevoGI lit this map: its faceted round walls get smooth normals too (R_DevoGI_PatchVertexColors)
static bool gi_smoothMapNormals;

/*
Real-time lighting (r_devoGI_live 1). The bake's light split is kept here for the
whole map: the lamps and the sun are handed to the GPU every frame (see
R_DevoGI_FillLights), models read the light probes, and the lightmaps the GPU
gets hold bounce light only, with the sun's baked shadow in their alpha channel.
*/
static bool					gi_liveActive;
static dgLiveLighting		gi_live;
static std::vector<byte>	gi_liveAlpha;		// sun visibility per bounce-lightmap pixel
static int					gi_livePageSize;
// low spec's light directions (dgLiveLighting::lightDir) at the mask pages' size, for the
// lamp mask image's last band; and whether that band exists
static std::vector<byte>	gi_lightDirMap;
static bool					gi_dirBand;
static int					gi_maskLayers;		// layers in the lamp mask image (four channels each)

// a page set (pages x src x src, ch bytes per pixel) scaled to dst x dst: each pixel the
// average of the ones it covers (or the nearest one, scaling up)
static void R_DevoGI_ResamplePages( const byte *src, int pages, int srcSize, int ch, int dstSize, std::vector<byte> &out )
{
	out.assign( (size_t)pages * dstSize * dstSize * ch, 0 );
	for ( int p = 0; p < pages; p++ ) {
		const byte *s = &src[(size_t)p * srcSize * srcSize * ch];
		byte *d = &out[(size_t)p * dstSize * dstSize * ch];
		for ( int y = 0; y < dstSize; y++ ) {
			const int y0 = Q_min( srcSize - 1, y * srcSize / dstSize ), y1 = Q_max( y0 + 1, ( y + 1 ) * srcSize / dstSize );
			for ( int x = 0; x < dstSize; x++ ) {
				const int x0 = Q_min( srcSize - 1, x * srcSize / dstSize ), x1 = Q_max( x0 + 1, ( x + 1 ) * srcSize / dstSize );
				int sum[4] = { 0, 0, 0, 0 }, n = 0;
				for ( int yy = y0; yy < y1 && yy < srcSize; yy++ )
					for ( int xx = x0; xx < x1 && xx < srcSize; xx++, n++ )
						for ( int k = 0; k < ch; k++ )
							sum[k] += s[( yy * srcSize + xx ) * ch + k];
				for ( int k = 0; k < ch; k++ )
					d[( y * dstSize + x ) * ch + k] = (byte)( n ? sum[k] / n : 0 );
			}
		}
	}
}

/*
Low spec shadows (r_devoGI_live 0, r_devoGI_lowShadows 1): all light stays baked, and
only the characters get real-time shadows. The sun's shadow map and the near-light
shadow views draw the characters alone; where one blocks the light, the shader takes
that light's baked share back out of the lightmap - the sun's as far as the bake says
the spot sees the sun (the lightmap's alpha), a light source's as far as its baked
mask says. So the shadow sits exactly in the baked light, never under a roof or
through a wall.
*/
static bool					gi_lowShadows;
static int					gi_maskPageSize;	// the masks' page size (low spec: half the lightmaps')
static bool					gi_lowMasks;		// low spec: the bake has light source masks (they are freed once uploaded)

// the sun's real-time shadow maps, two cascades (see R_DevoGI_SunShadowView)
static float				gi_shadowMvp[2][16];	// world -> each cascade, as last drawn
static float				gi_shadowTexelWorld[2];	// size of one shadow-map pixel, in game units
static bool					gi_shadowValid[2];

/*
Near-lamp shadows, this frame: the lights chosen for them (R_DevoGI_LampShadowViews,
front end) and, per cube side, the shadow-map tile it was drawn into (-1 = nothing
moving on that side, so it wasn't drawn). The backend fills in each tile's matrix
as it draws it (R_DevoGI_SunShadowDrawn) and the light list picks them up.
*/
struct giLampShadow {
	vec3_t	origin;		// where the light is (matches its entry in the light list)
	float	reach;
	float	strength;	// 0..1: fades in from the edge of r_devoGI_lampShadowRange, no popping
	int		tile[6];	// +X -X +Y -Y +Z -Z
};
static giLampShadow			gi_lampShadow[DEVO_LAMP_SHADOW_MAX];

// the live lights' fade in and out, per light source (see R_DevoGI_FillLights)
static std::vector<float>	gi_lightFade;
static std::vector<char>	gi_lightPicked;
static int					gi_lightFadeMs;
static int					gi_numLampShadows;
static float				gi_lampShadowMvp[DEVO_LAMP_SHADOW_MAX * 6][16];
static bool					gi_lampShadowValid[DEVO_LAMP_SHADOW_MAX * 6];
static const float			gi_lampShadowFov = 96.0f;	// a little over 90: the sides overlap,
														// so soft-edge lookups never run off a tile

// lightmap bytes -> the GPU's lightmap values (the map's overbright shift, as R_LoadLightmaps does)
static float R_DevoGI_Shift( void ) {
	return powf( 2.0f, (float)( r_mapOverBrightBits->integer - tr.overbrightBits ) );
}

/*
Maps made for rend2 (the modern OpenJK renderer) already bring their own,
better lighting: HDR lightmaps (maps/<name>/lm_0000.hdr), an HDR light grid
(lightgrid.raw) and HDR vertex light (vertlight.raw). DevoGI on top of those would
only fight them, so it stays off for such maps - it is meant for the older maps that
have none of this. Reflection probes alone (cubemaps/<name>/env.json) don't count:
PBR texture packs add them for the original maps, whose lighting is still the old one.
*/
static qboolean R_DevoGI_IsRend2Map( const char *mapName )
{
	char base[MAX_QPATH];
	COM_StripExtension( COM_SkipPath( (char *)mapName ), base, sizeof( base ) );
	static const char *patterns[] = {
		"maps/%s/lm_0000.hdr", "maps/%s/lm_0000.tga", "maps/%s/lightgrid.raw",
		"maps/%s/vertlight.raw",
	};
	for ( const char *pattern : patterns ) {
		char f[MAX_QPATH];
		Com_sprintf( f, sizeof( f ), pattern, base );
		if ( ri.FS_ReadFile( f, NULL ) > 0 ) {
			ri.Printf( PRINT_ALL, "DevoGI: %s brings its own rend2 lighting (%s), DevoGI stays off\n", base, f );
			return qtrue;
		}
	}
	return qfalse;
}

byte *R_DevoGI_Process( const char *mapName, const byte *fileBase, const dheader_t *header, int maxScale, int *outPageSize, int *outNumPages )
{
	*outPageSize = 128;
	*outNumPages = 0;
	gi_vertexColors.clear();
	gi_vertexLamps.clear();
	gi_vertexLampsBaked = false;
	gi_lightmapMoves.clear();
	gi_smoothMapNormals = false;
	gi_liveActive = false;
	gi_lowShadows = false;
	gi_lowMasks = false;
	gi_live = dgLiveLighting();
	gi_liveAlpha.clear();
	gi_lightDirMap.clear();
	gi_dirBand = false;
	gi_maskLayers = 0;
	gi_shadowValid[0] = gi_shadowValid[1] = false;
	gi_numLampShadows = 0;
	gi_lightFade.clear();		// a new map's lights fade in from dark
	gi_lightPicked.clear();
	if ( !r_devoGI || !r_devoGI->integer )
		return NULL;
	if ( R_DevoGI_IsRend2Map( mapName ) )
		return NULL;
	if ( header->lumps[LUMP_LIGHTMAPS].filelen < 128 * 128 * 3 )
		return NULL;	// maps with external lightmap images are not supported yet

	DG_SetHost( &gi_host );
	DG_SetMaxScale( maxScale );		// an EQ bake brings its own resolution
	const dgSettings settings = R_DevoGI_Settings();
	const int scale = DG_ChooseScale( settings, maxScale );

	char base[MAX_QPATH], cacheName[MAX_QPATH];
	COM_StripExtension( mapName, base, sizeof( base ) );
	// the full bake and the live bake are different files, so switching r_devoGI_live
	// back and forth never has to bake again
	R_DevoGI_BakeName( base, r_devoGI_live->integer != 0, cacheName, sizeof( cacheName ), true );
	const uint64_t bspHash = DG_BspHash( fileBase );
	const uint64_t settingsHash = DG_SettingsHash( settings, scale );

	// ---- 0. prebake: also prepare the other performance mode's file, if asked to ----
	// (first, so the two bakes never sit in memory at the same time)
	const int prebakeSet = r_devoGI_prebakeSet->integer;
	const bool live = r_devoGI_live->integer != 0;
	const bool wantOther = r_devoGI_prebake->integer
		&& ( prebakeSet == 3 || ( prebakeSet == 1 && !live ) || ( prebakeSet == 2 && live ) );
	if ( wantOther ) {
		dgSettings other = settings;
		other.liveOnly = live ? 0 : 1;
		const int otherScale = DG_ChooseScale( other, maxScale );
		const uint64_t otherHash = DG_SettingsHash( other, otherScale );
		char otherName[MAX_QPATH];
		R_DevoGI_BakeName( base, !live, otherName, sizeof( otherName ), true );
		// read only the file's header to see whether it is still good
		bool upToDate = false;
		fileHandle_t f;
		const std::string big = R_DevoGI_BigFile( otherName );
		if ( !big.empty() ) {
			std::vector<byte> head( DG_CacheHeaderSize() );
			FILE *bf = fopen( big.c_str(), "rb" );
			upToDate = bf && fread( head.data(), 1, head.size(), bf ) == head.size()
				&& DG_CacheHeaderMatches( head.data(), head.size(), DG_BspHash( fileBase ), otherHash );
			if ( bf )
				fclose( bf );
		} else if ( ri.FS_FOpenFileRead( otherName, &f, qfalse ) > 0 && f ) {
			std::vector<byte> head( DG_CacheHeaderSize() );
			const int got = ri.FS_Read( head.data(), (int)head.size(), f );
			ri.FS_FCloseFile( f );
			upToDate = got == (int)head.size() && DG_CacheHeaderMatches( head.data(), head.size(), DG_BspHash( fileBase ), otherHash );
		}
		if ( !upToDate ) {
			ri.Printf( PRINT_ALL, "DevoGI: prebaking %s for the other performance mode\n", otherName );
			dgResult otherResult;
			if ( DG_Bake( mapName, fileBase, other, otherScale, otherResult ) ) {
				R_DevoGI_BakeName( base, !live, otherName, sizeof( otherName ), false );
				const std::vector<byte> file = DG_WriteCache( DG_BspHash( fileBase ), otherHash, otherResult );
				R_DevoGI_SaveBake( otherName, file );
			}
		}
	}

	dgResult result;
	bool haveResult = false;
	bool askedRebake = false;

	// ---- 1. is there a baked file for exactly this map and these settings? ----
	if ( !r_devoGI_rebuild->integer ) {
		giBakeFile cache( cacheName );
		if ( cache.data ) {
			haveResult = DG_ReadCache( cache.data, cache.size, fileBase, bspHash, settingsHash, scale, result );
			const char *question = NULL;
			if ( haveResult && DG_MaterialsChanged( result.materials.data(), result.materials.size() ) )
				question = "Texture and shader change detected. Rebake?";
			if ( !haveResult ) {
				// it fits the map and the detail, only not the settings key: the lighting
				// settings changed, or (bakes from before textures were tracked) the shaders
				DG_SetAcceptAnySettings( true );
				haveResult = DG_ReadCache( cache.data, cache.size, fileBase, bspHash, settingsHash, scale, result );
				DG_SetAcceptAnySettings( false );
				if ( haveResult )
					question = result.materials.empty() ? "Texture and shader change detected. Rebake?"
						: "Lighting settings changed. Rebake?";
			}
			cache.Free();
			if ( question ) {
				ri.Printf( PRINT_ALL, "DevoGI: %s: %s\n", base, question );
				if ( R_DevoGI_AskRebake( base, question ) ) {
					haveResult = false;
					askedRebake = true;
					result = dgResult();
				} else {
					ri.Printf( PRINT_ALL, "DevoGI: keeping the existing bake of %s\n", base );
				}
			}
			if ( haveResult )
				ri.Printf( PRINT_ALL, "DevoGI: using baked lighting from %s (%dx%d lightmaps)\n", cacheName, result.pageSize, result.pageSize );
			else if ( askedRebake )
				ri.Printf( PRINT_ALL, "DevoGI: baking %s again\n", cacheName );
			else
				ri.Printf( PRINT_ALL, "DevoGI: %s is out of date (map or settings changed), baking again\n", cacheName );
		}
	}
	ri.Cvar_Set( "r_devoGI_rebuild", "0" );

	// ---- 2. no: bake it, and save the result for next time ----
	if ( !haveResult ) {
		if ( !r_devoGI_prebake->integer && !askedRebake ) {
			ri.Printf( PRINT_ALL, "DevoGI: no baked lighting for %s and in-game baking is off (r_devoGI_prebake 0): original lighting\n", base );
			return NULL;
		}
		if ( !DG_Bake( mapName, fileBase, settings, scale, result ) )
			return NULL;
		const std::vector<byte> file = DG_WriteCache( bspHash, settingsHash, result );
		R_DevoGI_BakeName( base, r_devoGI_live->integer != 0, cacheName, sizeof( cacheName ), false );
		R_DevoGI_SaveBake( cacheName, file );
	}

	gi_vertexColors.swap( result.vertexColors );
	gi_vertexLamps.swap( result.vertexLamps );
	// the bake may have given some surfaces their own lightmap spot on new pages
	// (see dgLightmapMove): the renderer loads that many pages, and the surfaces
	// are moved before it builds them (R_DevoGI_PatchVertexColors)
	gi_lightmapMoves.swap( result.lightmapMoves );
	*outNumPages = DG_NumPages( result );
	gi_smoothMapNormals = true;

	// the full bake's light, lamps and sun included, for what the ray-traced reflections hit
	// (tr_devo_rt.cpp): live lighting hands the GPU only the bounce light below
	R_DevoRT_SetBakedLight( result.lightmaps.data(), DG_NumPages( result ), result.pageSize );

	// ---- 3a. real-time lighting: the GPU gets bounce light only, the lamps come live ----
	const int numPages = (int)( result.lightmaps.size() / ( (size_t)result.pageSize * result.pageSize * 3 ) );
	const int bs = result.live.bouncePageSize;
	// live light is drawn by the renderer's GPU light path (r_normalMapping/r_specularMapping
	// on, r_dlightMethod 1); without it the full bake is the only option
	const bool gpuLights = vk.useGPUDLight ? true : false;
	if ( r_devoGI_live->integer && !gpuLights )
		ri.Printf( PRINT_ALL, "DevoGI: real-time lighting needs r_normalMapping 1, r_specularMapping 1 and r_dlightMethod 1; using the full bake\n" );
	if ( r_devoGI_live->integer && gpuLights && result.live.relit && bs > 0
		&& result.live.bounce.size() == (size_t)numPages * bs * bs * 4 ) {
		const size_t pixels = (size_t)numPages * bs * bs;
		byte *out = (byte *)Z_Malloc( (int)( pixels * 3 ), TAG_BSP, qfalse );
		gi_liveAlpha.resize( pixels );
		for ( size_t i = 0; i < pixels; i++ ) {
			out[i * 3 + 0] = result.live.bounce[i * 4 + 0];
			out[i * 3 + 1] = result.live.bounce[i * 4 + 1];
			out[i * 3 + 2] = result.live.bounce[i * 4 + 2];
			gi_liveAlpha[i] = result.live.bounce[i * 4 + 3];
		}
		gi_maskLayers = result.live.MaskLayers();
		result.live.bounce.clear();
		result.live.bounce.shrink_to_fit();
		gi_live = std::move( result.live );
		gi_livePageSize = bs;
		gi_liveActive = true;

		/*
		The direction each spot's baked light comes from: high spec turns its baked light to
		the normal map and the height field by it (see devoInnerDir in gen_frag). It rides
		along as the last band of the lamp mask image. A high spec bake brings its own, at its
		own resolution; one baked before that reads it from the low spec bake of this exact
		map, scaled to the bounce maps' size (any low spec bake will do, whatever its settings
		- it must only have the same pages).
		*/
		if ( gi_live.lampsBaked && !gi_live.lampMask.empty() && gi_live.lightDir.size() == (size_t)numPages * bs * bs * 4 ) {
			gi_lightDirMap.swap( gi_live.lightDir );
			gi_live.lightDir.clear();
			gi_dirBand = true;
			ri.Printf( PRINT_ALL, "DevoGI: the normal maps follow the baked light's direction (from this bake)\n" );
		} else if ( gi_live.lampsBaked && !gi_live.lampMask.empty() ) {
			char lowName[MAX_QPATH];
			R_DevoGI_BakeName( base, false, lowName, sizeof( lowName ), true );
			giBakeFile lowFile( lowName );
			if ( lowFile.data ) {
				dgSettings lowSet = settings;
				lowSet.liveOnly = 0;
				const int lowScale = DG_ChooseScale( lowSet, maxScale );
				dgResult low;
				DG_SetAcceptAnySettings( true );
				const bool ok = DG_ReadCache( lowFile.data, lowFile.size, fileBase, bspHash,
					DG_SettingsHash( lowSet, lowScale ), lowScale, low );
				DG_SetAcceptAnySettings( false );
				lowFile.Free();
				const int lps = low.pageSize;
				const bool fits = ok && lps > 0 && DG_NumPages( low ) == numPages && low.lightmapMoves.size() == gi_lightmapMoves.size()
					&& low.lightmaps.size() == (size_t)numPages * lps * lps * 3;
				const int lbs = fits ? low.live.bouncePageSize : 0;
				if ( lbs > 0 && low.live.lightDir.size() == (size_t)numPages * lbs * lbs * 4 ) {
					// each bounce map pixel: the average of the low spec pixels it covers
					R_DevoGI_ResamplePages( low.live.lightDir.data(), numPages, lbs, 4, bs, gi_lightDirMap );
					gi_dirBand = true;
					ri.Printf( PRINT_ALL, "DevoGI: the normal maps follow the baked light's direction (from %s)\n", lowName );
				} else {
					ri.Printf( PRINT_ALL, "DevoGI: %s has no light directions for this bake: the normal maps follow the live lamps only\n", lowName );
				}
			}
		}
		ri.Printf( PRINT_ALL, "DevoGI: real-time lighting: %d lamps%s live, bounce light baked (%dx%d)\n",
			(int)gi_live.fixtures.size(), gi_live.hasSun ? " and the sun" : "", bs, bs );
		*outPageSize = bs;
		return out;
	}
	if ( r_devoGI_live->integer && gpuLights )
		ri.Printf( PRINT_ALL, "DevoGI: real-time lighting needs a relit map; using the full bake\n" );

	// ---- 3b. the full bake: hand the lightmaps to R_LoadLightmaps ----
	// (the light probes stay: models are lit from them, see R_DevoGI_EntityLighting)
	// Low spec shadows (see gi_lowShadows): the characters' shadows need to know how much
	// of the sun each lightmap pixel sees - the bounce maps carry it in their alpha, at
	// half the lightmaps' size: scaled up into the lightmaps' alpha.
	if ( r_devoGI_lowShadows->integer && gpuLights && result.live.relit && bs > 0
		&& result.live.bounce.size() == (size_t)numPages * bs * bs * 4 ) {
		const int ps = result.pageSize;
		gi_liveAlpha.resize( (size_t)numPages * ps * ps );
		for ( int p = 0; p < numPages; p++ ) {
			const byte *src = &result.live.bounce[(size_t)p * bs * bs * 4];
			byte *dst = &gi_liveAlpha[(size_t)p * ps * ps];
			for ( int y = 0; y < ps; y++ ) {
				const float fy = Com_Clamp( 0.0f, (float)( bs - 1 ), ( y + 0.5f ) * bs / ps - 0.5f );
				const int y0 = (int)fy, y1 = Q_min( bs - 1, y0 + 1 );
				const float ty = fy - y0;
				for ( int x = 0; x < ps; x++ ) {
					const float fx = Com_Clamp( 0.0f, (float)( bs - 1 ), ( x + 0.5f ) * bs / ps - 0.5f );
					const int x0 = (int)fx, x1 = Q_min( bs - 1, x0 + 1 );
					const float tx = fx - x0;
					const float a = src[( y0 * bs + x0 ) * 4 + 3] * ( 1 - tx ) + src[( y0 * bs + x1 ) * 4 + 3] * tx;
					const float b = src[( y1 * bs + x0 ) * 4 + 3] * ( 1 - tx ) + src[( y1 * bs + x1 ) * 4 + 3] * tx;
					dst[y * ps + x] = (byte)( a * ( 1 - ty ) + b * ty + 0.5f );
				}
			}
		}
		gi_livePageSize = ps;
		gi_maskPageSize = bs;
		gi_lowShadows = true;
		gi_lowMasks = !result.live.lampMask.empty();
		// where the direct light comes from (rides along as the lamp masks' last band)
		if ( gi_lowMasks && result.live.lightDir.size() == (size_t)numPages * bs * bs * 4 ) {
			gi_lightDirMap.swap( result.live.lightDir );
			gi_dirBand = true;
			ri.Printf( PRINT_ALL, "DevoGI: low spec: the normal maps follow the baked light's direction\n" );
		}
		ri.Printf( PRINT_ALL, "DevoGI: low spec: everything baked, characters cast real-time shadows%s\n",
			result.live.lampMask.empty() ? " from the sun (this bake has no light source masks yet: rebake for those indoors)" : " from the sun and the light sources" );
	}
	gi_maskLayers = result.live.MaskLayers();
	result.live.bounce.clear();
	result.live.bounce.shrink_to_fit();
	gi_live = std::move( result.live );
	byte *out = (byte *)Z_Malloc( (int)result.lightmaps.size(), TAG_BSP, qfalse );
	memcpy( out, result.lightmaps.data(), result.lightmaps.size() );
	*outPageSize = result.pageSize;
	return out;
}

/*
===========================================================================
Real-time lighting (r_devoGI_live 1)

Stage 2 of moving DevoGI to live light: the lamps and the sun are drawn by
the GPU every frame, per pixel, with the same strength the bake gave them,
while bounce light still comes from the bake. Lamp shadows come next; until
then the sun uses its baked shadow (the alpha channel of the lightmaps, and
the light probes for models).
===========================================================================
*/

// the sun's baked visibility for one lightmap pixel, 0..1 (1 when live lighting is off)
float R_DevoGI_LightmapAlpha( int page, int pixel )
{
	if ( !( gi_liveActive || gi_lowShadows ) || gi_liveAlpha.empty() )
		return 1.0f;
	const size_t i = (size_t)page * gi_livePageSize * gi_livePageSize + pixel;
	return i < gi_liveAlpha.size() ? gi_liveAlpha[i] / 255.0f : 1.0f;
}

// moving parts of the map (lifts, doors) are lit per pixel like the map itself (r_devoGI_movers)
qboolean R_DevoGI_MoverLighting( void )
{
	return ( r_devoGI_movers && r_devoGI_movers->integer ) ? qtrue : qfalse;
}

qboolean R_DevoGI_LiveActive( void )
{
	return gi_liveActive ? qtrue : qfalse;
}

// low spec shadows on (see gi_lowShadows): only the characters go into the shadow views
qboolean R_DevoGI_LowShadows( void )
{
	return gi_lowShadows ? qtrue : qfalse;
}

/*
DevoGI draws the characters' shadows itself (high spec, or low spec with
r_devoGI_lowShadows): then the game's old stencil and projected shadows (cg_shadows 2
and 3) stay off - they know nothing about where the light comes from and show
through floors and walls.
*/
qboolean R_DevoGI_OwnShadows( void )
{
	return ( gi_liveActive || gi_lowShadows ) ? qtrue : qfalse;
}

// how many lightmap pixels one lamp mask pixel covers per side (low spec: 2)
int R_DevoGI_LampMaskScale( int lightmapSize )
{
	return ( gi_lowShadows && gi_maskPageSize > 0 && lightmapSize > gi_maskPageSize ) ? lightmapSize / gi_maskPageSize : 1;
}

/*
A character: a player or an NPC (an animated Ghoul2 model that isn't a pickup lying
around). In low spec only these cast real-time shadows.
*/
qboolean R_DevoGI_IsCharacter( const refEntity_t *e )
{
	return ( e->reType == RT_MODEL && e->ghoul2 && !R_DevoGI_IsPickup( e ) ) ? qtrue : qfalse;
}

// a half float (from the probes) -> float
static float R_DevoGI_Half( uint16_t h )
{
	const uint32_t sign = ( h & 0x8000u ) << 16;
	int exp = ( h >> 10 ) & 0x1f;
	uint32_t mant = h & 0x3ffu;
	uint32_t bits;
	if ( exp == 0 ) {
		if ( !mant )
			bits = sign;
		else {	// a denormal: normalise it
			exp = 1;
			while ( !( mant & 0x400u ) ) { mant <<= 1; exp--; }
			mant &= 0x3ffu;
			bits = sign | ( (uint32_t)( exp + 112 ) << 23 ) | ( mant << 13 );
		}
	} else {
		bits = sign | ( (uint32_t)( exp + 112 ) << 23 ) | ( mant << 13 );
	}
	float f;
	memcpy( &f, &bits, 4 );
	return f;
}

/*
Light for a model (player, weapon, item) from the 8 light probes around it, so
models get exactly the light the walls around them got, instead of the map's
old light grid from q3map2. Each probe holds the light arriving from 6
directions; blended between the 8 probes, that "ambient cube" becomes the
game's model lighting: an ambient part (what the model's darkest side gets), a
directed part, and the direction it comes from.
  - full bake (r_devoGI_live 0): bounce + direct light (lamps, sun)
  - live lighting: bounce light only; lamps and the sun are added per pixel
Values are in the 0..255 range the renderer uses for model lighting. Returns
false when the map has no DevoGI light probes.
*/
// the 8 probes around 'point' blended into one ambient cube (light arriving from +X -X
// +Y -Y +Z -Z, in lightmap units) and how much of the sun they see; false without probes
static bool R_DevoGI_ProbeCube( const vec3_t point, bool withDirect, float cube[6][3], float *sunVis )
{
	if ( gi_live.probes.empty() || gi_live.probeValid.empty() )
		return false;
	const int *dims = gi_live.probeDims;
	float f[3];
	int c0[3];
	for ( int k = 0; k < 3; k++ ) {
		const float g = ( point[k] - gi_live.probeOrigin[k] ) / gi_live.probeSpacing;
		c0[k] = Com_Clampi( 0, Q_max( 0, dims[k] - 2 ), (int)floorf( g ) );
		f[k] = Com_Clamp( 0.0f, 1.0f, g - c0[k] );
	}
	memset( cube, 0, sizeof( float ) * 18 );
	float sun = 0, wsum = 0;
	for ( int corner = 0; corner < 8; corner++ ) {
		const int x = Q_min( dims[0] - 1, c0[0] + ( corner & 1 ) );
		const int y = Q_min( dims[1] - 1, c0[1] + ( ( corner >> 1 ) & 1 ) );
		const int z = Q_min( dims[2] - 1, c0[2] + ( corner >> 2 ) );
		float w = ( ( corner & 1 ) ? f[0] : 1 - f[0] ) * ( ( corner & 2 ) ? f[1] : 1 - f[1] ) * ( ( corner & 4 ) ? f[2] : 1 - f[2] );
		const size_t i = ( (size_t)z * dims[1] + y ) * dims[0] + x;
		if ( !gi_live.probeValid[i] )
			w *= 0.05f;		// a probe inside a wall only counts if nothing better is near
		for ( int a = 0; a < 6; a++ ) {
			for ( int k = 0; k < 3; k++ ) {
				float v = R_DevoGI_Half( gi_live.probes[i * 18 + a * 3 + k] );
				if ( withDirect )
					v += R_DevoGI_Half( gi_live.probesDirect[i * 18 + a * 3 + k] );
				cube[a][k] += w * v;
			}
		}
		sun += w * ( gi_live.probeSun.size() > i ? gi_live.probeSun[i] / 255.0f : 1.0f );
		wsum += w;
	}
	if ( wsum <= 0 )
		return false;
	for ( int a = 0; a < 6; a++ )
		for ( int k = 0; k < 3; k++ )
			cube[a][k] /= wsum;
	*sunVis = sun / wsum;
	return true;
}

qboolean R_DevoGI_EntityLighting( const vec3_t point, vec3_t ambient, vec3_t directed, vec3_t lightDir, float *sunVis )
{
	const bool withDirect = !gi_liveActive && gi_live.probesDirect.size() == gi_live.probes.size();
	float cube[6][3];
	if ( !R_DevoGI_ProbeCube( point, withDirect, cube, sunVis ) )
		return qfalse;
	const float shift = R_DevoGI_Shift();
	for ( int a = 0; a < 6; a++ )
		for ( int k = 0; k < 3; k++ )
			cube[a][k] *= shift;

	if ( !withDirect ) {
		// live lighting: only the soft bounce light, the same from all sides
		for ( int k = 0; k < 3; k++ ) {
			ambient[k] = ( cube[0][k] + cube[1][k] + cube[2][k] + cube[3][k] + cube[4][k] + cube[5][k] ) / 6.0f;
			directed[k] = 0;
		}
		return qtrue;
	}

	// where most light comes from: the brightness difference between opposite sides
	auto luma = []( const float *c ) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; };
	vec3_t dir = { luma( cube[0] ) - luma( cube[1] ), luma( cube[2] ) - luma( cube[3] ), luma( cube[4] ) - luma( cube[5] ) };
	if ( VectorNormalize( dir ) < 1e-3f )
		VectorSet( dir, 0, 0, 1 );
	// the ambient cube seen from a direction n: sum of n.x^2 * (+X or -X side) and so on
	auto look = [&]( const vec3_t n, float out[3] ) {
		for ( int k = 0; k < 3; k++ ) {
			out[k] = n[0] * n[0] * cube[n[0] > 0 ? 0 : 1][k]
				   + n[1] * n[1] * cube[n[1] > 0 ? 2 : 3][k]
				   + n[2] * n[2] * cube[n[2] > 0 ? 4 : 5][k];
		}
	};
	vec3_t back = { -dir[0], -dir[1], -dir[2] };
	float lit[3], shade[3];
	look( dir, lit );
	look( back, shade );
	for ( int k = 0; k < 3; k++ ) {
		ambient[k] = shade[k];							// the dark side gets this
		directed[k] = Q_max( 0.0f, lit[k] - shade[k] );	// the lit side gets this on top
	}
	VectorCopy( dir, lightDir );
	return qtrue;
}

/*
The lamps for this frame. The GPU's light list holds 64 lights and the game's
own dynamic lights (blaster bolts, sabers) come first, so we pick the lamps
that matter most from where the camera is: in reach, in a part of the map the
camera can see, and bright for their distance. Each lamp fades out smoothly
before its reach, so lamps entering or leaving the list don't pop.
*/
/*
Real-time sun shadows. Once per frame the scene is drawn from the sun into a depth
image (see vk_devo_shadow.cpp), twice: a sharp "cascade" for the area around the
player and a coarser one that reaches across the whole map. Each view is
orthographic - parallel rays, like real sunlight - over a square in front of the
sun, and the square only ever moves in steps of exactly one shadow-map pixel, so
shadow edges stay perfectly still while the player walks around.
*/
qboolean R_DevoGI_SunShadowView( const viewParms_t *mainView, viewParms_t *out, int cascade )
{
	if ( !( gi_liveActive || gi_lowShadows ) || !gi_live.hasSun || !( r_devoGI_sunShadow->integer || R_DevoFullRender_Active() ) || !vk_devoShadow.active
		|| ( tr.refdef.rdflags & RDF_NOWORLDMODEL ) || cascade < 0 || cascade > 1 )
		return qfalse;
	// (the coarse one only with r_devoGI_sunShadowFar: without it the sharp one fades
	// straight into the baked shadows at its border)
	// (fullrender: the distant sun shadows always, and both reaches as far as they go)
	if ( cascade == 1 && !r_devoGI_sunShadowFar->integer && !R_DevoFullRender_Active() )
		return qfalse;

	// The shadow map has a fixed number of pixels, so the wider a cascade reaches, the
	// bigger each pixel gets. Both are kept in a range where a shadow pixel stays small
	// (a few game units at most at 2048): with a far cascade of 16000 one pixel was 16
	// units, thin casters vanished and shadows jumped as the player moved.
	const bool fullRender = R_DevoFullRender_Active() != qfalse;
	const float nearRange = fullRender ? 2048.0f : Com_Clamp( 256.0f, 2048.0f, r_devoGI_sunShadowRange->value );
	const float range = cascade == 0 ? nearRange
		: fullRender ? 8192.0f
		: Com_Clamp( nearRange * 2.0f, 8192.0f, r_devoGI_sunShadowRangeFar->value );	// half the square's side
	const float distance = range + 4096.0f;		// the sun's camera sits this far away, above every caster
	const int size = (int)vk_devoShadow.size;

	// the sun camera's axes: forward points from the sun to the ground
	vec3_t forward, left, up, hint = { 0, 0, 1 };
	VectorScale( gi_live.sunDir, -1.0f, forward );
	if ( fabsf( forward[2] ) > 0.99f )
		VectorSet( hint, 1, 0, 0 );
	CrossProduct( hint, forward, left );
	VectorNormalize( left );
	CrossProduct( forward, left, up );

	// centre of the square: a little ahead of the player (level, not up or down where the
	// player looks), snapped to whole shadow-map pixels
	const float texel = 2.0f * range / size;
	vec3_t centre, ahead = { mainView->ori.axis[0][0], mainView->ori.axis[0][1], 0.0f };
	if ( VectorNormalize( ahead ) < 0.01f )
		VectorClear( ahead );
	VectorMA( mainView->ori.origin, range * 0.4f, ahead, centre );
	const float cx = floorf( DotProduct( centre, left ) / texel ) * texel;
	const float cy = floorf( DotProduct( centre, up ) / texel ) * texel;
	const float cz = DotProduct( centre, forward );
	VectorScale( left, cx, centre );
	VectorMA( centre, cy, up, centre );
	VectorMA( centre, cz, forward, centre );

	Com_Memset( out, 0, sizeof( *out ) );
	out->viewportX = cascade * size;	// both cascades side by side in one image, on top
	out->viewportY = (int)vk_devoShadow.height - size;	// (viewports count from the bottom)
	out->viewportWidth = out->viewportHeight = size;
	out->scissorX = out->viewportX;
	out->scissorY = out->viewportY;
	out->scissorWidth = out->scissorHeight = size;
	out->portalView = PV_NONE;
	out->fovX = out->fovY = 90.0f;		// unused: the projection is orthographic
	VectorMA( centre, -distance, forward, out->ori.origin );
	VectorCopy( forward, out->ori.axis[0] );
	VectorCopy( left, out->ori.axis[1] );
	VectorCopy( up, out->ori.axis[2] );
	// out in the void the camera sees no PVS, so nothing is hidden from the sun
	VectorCopy( out->ori.origin, out->pvsOrigin );
	out->zNear = 16.0f;
	out->devoShadow = cascade + 1;
	out->devoShadowRange = range;

	gi_shadowTexelWorld[cascade] = texel;
	return qtrue;
}

// the backend has drawn one of the sun's views: remember how to find a world position in it
void R_DevoGI_SunShadowDrawn( const viewParms_t *view )
{
	// the same transform the GPU used to draw the view (see get_mvp_transform)
	float proj[16];
	Com_Memcpy( proj, view->projectionMatrix, sizeof( proj ) );
	proj[5] = -proj[5];

	if ( DEVO_LAMP_VIEW( *view ) ) {	// a side of a near lamp's cube
		const int tile = view->devoShadow - 3;
		if ( tile >= DEVO_LAMP_SHADOW_MAX * 6 )
			return;
		myGlMultMatrix( view->world.modelViewMatrix, proj, gi_lampShadowMvp[tile] );
		gi_lampShadowValid[tile] = true;
		return;
	}

	const int cascade = view->devoShadow - 1;
	if ( cascade < 0 || cascade > 1 )
		return;
	myGlMultMatrix( view->world.modelViewMatrix, proj, gi_shadowMvp[cascade] );
	gi_shadowValid[cascade] = true;
}

/*
Near-lamp shadows (the third lamp tier). Cheap on purpose: only lights close to the
camera, only when something that moves - a player (the camera's own included), a
weapon, a door - is within their reach, and only the sides of the light's cube that
something moves in. Those views draw just the moving things, a few thousand
triangles. The level's shadows from the lamps are baked; these add the movers'.
Lights: the map's lamps that have a baked mask channel (their live light can take
the baked light back out where a mover blocks it) and the game's own lights -
sabers, blaster bolts. Fills in 'out' with the views to draw, returns how many.
*/
/*
Is this entity a pickup item: a weapon, medpack, bacta, ammo, shield or flag lying in
the level? The game gives the renderer no item flag, so this goes by the model's path:
pickup models live under models/items, models/map_objects/mp, models/weapons2 (the
world model of a weapon on the floor; a weapon in a player's hand is part of the
player's own model) and models/flags.
*/
qboolean R_DevoGI_IsPickup( const refEntity_t *e )
{
	if ( e->reType != RT_MODEL || !e->hModel )
		return qfalse;
	const model_t *model = R_GetModelByHandle( e->hModel );
	if ( !model || model->type == MOD_BRUSH )
		return qfalse;
	static const char *prefixes[] = { "models/items/", "models/map_objects/mp/", "models/weapons2/", "models/flags/" };
	for ( const char *prefix : prefixes )
		if ( !Q_stricmpn( model->name, prefix, (int)strlen( prefix ) ) )
			return qtrue;
	return qfalse;
}

/*
Can the camera see any part of a lamp (vis)? A glowing surface can be a whole lava
tube: its middle may lie in a part of the map the camera can't see while its near end
is in plain view, and tested from the middle alone its light switched off and on as
the player walked past walls. Its middle, its point nearest the camera and its four
corners are tried; a point light is tried as a point.
*/
static bool DG_FixtureInPVS( const vec3_t viewOrg, const dgFixture &fx )
{
	if ( R_inPVS( viewOrg, fx.origin, NULL ) )
		return true;
	if ( fx.halfU <= 0.0f && fx.halfV <= 0.0f )
		return false;
	vec3_t u, v, d, p;
	VectorCopy( fx.axisU, u );
	CrossProduct( fx.normal, u, v );
	// (a hair off the surface, so a point on a wall isn't inside it)
	vec3_t base;
	VectorMA( fx.origin, 2.0f, fx.normal, base );
	VectorSubtract( viewOrg, base, d );
	const float cu = Com_Clamp( -fx.halfU, fx.halfU, DotProduct( d, u ) );
	const float cv = Com_Clamp( -fx.halfV, fx.halfV, DotProduct( d, v ) );
	VectorMA( base, cu, u, p );
	VectorMA( p, cv, v, p );
	if ( R_inPVS( viewOrg, p, NULL ) )
		return true;
	for ( int k = 0; k < 4; k++ ) {
		VectorMA( base, ( k & 1 ) ? fx.halfU : -fx.halfU, u, p );
		VectorMA( p, ( k & 2 ) ? fx.halfV : -fx.halfV, v, p );
		if ( R_inPVS( viewOrg, p, NULL ) )
			return true;
	}
	return false;
}

int R_DevoGI_LampShadowViews( viewParms_t *out, int maxViews )
{
	gi_numLampShadows = 0;
	Com_Memset( gi_lampShadowValid, 0, sizeof( gi_lampShadowValid ) );
	// (low spec picks them exactly as high spec does: the same lights, the same fading)
	const int wanted = R_DevoFullRender_Active() ? DEVO_LAMP_SHADOW_MAX	// (fullrender: all of them)
		: Com_Clampi( 0, DEVO_LAMP_SHADOW_MAX, r_devoGI_lampShadows->integer );
	if ( !( gi_liveActive || gi_lowShadows ) || !vk_devoShadow.active || !tr.world || wanted <= 0
		|| ( tr.refdef.rdflags & RDF_NOWORLDMODEL ) )
		return 0;

	// the things that move: a sphere around each
	struct mover { vec3_t centre; float radius; bool pickup; };
	static std::vector<mover> movers;
	movers.clear();
	for ( int i = 0; i < tr.refdef.num_entities; i++ ) {
		const refEntity_t &e = tr.refdef.entities[i].e;
		if ( e.reType != RT_MODEL || ( e.renderfx & ( RF_FIRST_PERSON | RF_DEPTHHACK | RF_NOSHADOW ) ) )
			continue;
		if ( gi_lowShadows && !R_DevoGI_IsCharacter( &e ) )
			continue;		// low spec: only the characters' shadows are real-time
		mover m;
		m.pickup = R_DevoGI_IsPickup( &e ) != qfalse;
		const model_t *model = R_GetModelByHandle( e.hModel );
		if ( model && model->type == MOD_BRUSH && model->data.bmodel ) {
			const bmodel_t *bm = model->data.bmodel;
			vec3_t mid, half;
			VectorAdd( bm->bounds[0], bm->bounds[1], mid );
			VectorScale( mid, 0.5f, mid );
			VectorSubtract( bm->bounds[1], mid, half );
			VectorAdd( e.origin, mid, m.centre );
			m.radius = VectorLength( half );
		} else {
			// a player stands on its origin and is about 64 tall; weapons and items are smaller
			VectorCopy( e.origin, m.centre );
			m.centre[2] += 16.0f;
			m.radius = 48.0f;
		}
		movers.push_back( m );
	}
	// (with nothing moving there is nothing to pick, but the lights picked before still
	// fade out below)

	/*
	The lights that may throw the movers' shadows. Ranked by how strongly they light the
	things that move - a light right by the stormtrooper matters even if it is not the
	one nearest the camera - and faded by their distance from the camera.
	Pickup items (weapons, medpacks, ammo...) sit still or turn on the spot, and their
	shadows show from far away: lights out to r_devoGI_itemShadowRange throw them too,
	in views that draw only the items. Only lights whose baked mask carries the level's
	own shadows (a mask channel) qualify that far out: one without would light through
	walls when drawn live.
	*/
	struct candidate { float dist; float score; vec3_t origin; float reach; bool itemsOnly; };
	static std::vector<candidate> cand;
	cand.clear();
	// (fullrender: every light in sight may throw them)
	const float range = R_DevoFullRender_Active() ? 16384.0f : Q_max( 64.0f, r_devoGI_lampShadowRange->value );
	const float itemRange = Q_max( range, r_devoGI_itemShadowRange->value );
	bool anyPickup = false;
	for ( const mover &m : movers )
		anyPickup |= m.pickup;
	/*
	A glowing surface is measured from its point nearest to whoever it lights, not from
	its middle. One lamp can be a whole lava tube: from its middle, far off, it scored
	too low to throw the player's shadow until the player stood right by that middle,
	and then the shadow faded in late - now it wins a slot as soon as it is the light
	that really falls on the player, a room away, and keeps it while they walk.
	*/
	auto nearestOf = [&]( const dgFixture *fx, const vec3_t origin, const vec3_t p, vec3_t out ) {
		VectorCopy( origin, out );
		if ( !fx || ( fx->halfU <= 0.0f && fx->halfV <= 0.0f ) )
			return;
		vec3_t u, v, n, d;
		VectorCopy( fx->axisU, u );
		VectorCopy( fx->normal, n );
		CrossProduct( n, u, v );
		VectorSubtract( p, origin, d );
		const float cu = Com_Clamp( -fx->halfU, fx->halfU, DotProduct( d, u ) );
		const float cv = Com_Clamp( -fx->halfV, fx->halfV, DotProduct( d, v ) );
		VectorMA( out, cu, u, out );
		VectorMA( out, cv, v, out );
	};
	auto consider = [&]( const vec3_t origin, float reach, float power, bool masked, const dgFixture *fx ) {
		vec3_t nearCam;
		nearestOf( fx, origin, tr.refdef.vieworg, nearCam );
		const float dist = Distance( nearCam, tr.refdef.vieworg );
		if ( reach < 8.0f )
			return;
		bool itemsOnly = false;
		if ( dist > range + reach ) {
			if ( !anyPickup || !masked || dist > itemRange + reach )
				return;
			itemsOnly = true;
		}
		if ( fx ? !DG_FixtureInPVS( tr.refdef.vieworg, *fx ) : !R_inPVS( tr.refdef.vieworg, origin, NULL ) )
			return;
		// (where the camera looks doesn't matter, as in the beta 0.0.1 release: a light
		// dropped for lying outside the view made the shadows pop in and out as the camera
		// turned)
		// how much of its light falls on the things that move
		float lit = 0.0f;
		for ( const mover &m : movers ) {
			if ( itemsOnly && !m.pickup )
				continue;
			if ( Distance( m.centre, origin ) > reach + m.radius )
				continue;
			vec3_t nearM;
			nearestOf( fx, origin, m.centre, nearM );
			const float d = Distance( m.centre, nearM );
			lit += power / ( d * d + 64.0f * 64.0f );
		}
		if ( lit <= 0.0f )
			return;
		const float reachOut = itemsOnly ? itemRange : range;
		candidate c;
		c.dist = dist;
		c.score = lit * Com_Clamp( 0.05f, 1.0f, ( reachOut + reach - dist ) / ( reachOut * 0.25f ) );
		VectorCopy( origin, c.origin );
		c.reach = reach;
		c.itemsOnly = itemsOnly;
		cand.push_back( c );
	};
	// every lamp may be one of the near ones - also those without a mask channel, which
	// are otherwise kept baked only: up close they are drawn live too (see the shader)
	// (low spec: only light sources with a baked mask - the shadow takes their baked
	// light back out, and only the mask knows where that light is)
	for ( const dgFixture &fx : gi_live.fixtures )
		// low spec: only light sources with a mask (it says where their baked light is)
		if ( !gi_lowShadows || fx.maskChannel >= 0 )
			consider( fx.origin, fx.reach, Q_max( fx.rgb[0], Q_max( fx.rgb[1], fx.rgb[2] ) ), fx.maskChannel >= 0, &fx );
	for ( int i = 0; i < tr.refdef.num_dlights; i++ ) {
		const dlight_t &dl = tr.refdef.dlights[i];
		consider( dl.origin, dl.radius, Q_max( dl.color[0], Q_max( dl.color[1], dl.color[2] ) ) * dl.radius * dl.radius, false, NULL );
	}
	// the near lights first (everything's shadows), then the item-only ones; strongest first
	std::sort( cand.begin(), cand.end(), []( const candidate &a, const candidate &b ) {
		return a.itemsOnly != b.itemsOnly ? !a.itemsOnly : a.score > b.score; } );

	/*
	Fading. Which lights get a shadow view changes as the player walks (something moves
	into a light's reach, another light takes its place, a wall cuts it off), and a
	shadow switching on or off at once is a pop. So each light's shadows fade in over a
	little more than a second after it is picked, and when it is no longer picked it
	keeps its view a little longer while they fade out again.
	*/
	const float fadeInTime = 1.2f, fadeOutTime = 0.8f;
	struct lampFade { vec3_t origin; float reach; bool itemsOnly; float fade; float strength; bool picked; };
	static std::vector<lampFade> fades;
	const int nowMs = ri.Milliseconds();
	static int lastMs = nowMs;
	const float dt = Com_Clamp( 0.0f, 0.1f, ( nowMs - lastMs ) / 1000.0f );
	lastMs = nowMs;
	for ( lampFade &f : fades )
		f.picked = false;
	auto fadeOf = [&]( const vec3_t origin ) -> lampFade * {
		for ( lampFade &o : fades )
			if ( DistanceSquared( o.origin, origin ) < 1.0f )
				return &o;
		return NULL;
	};
	auto ease = []( float x ) { return x * x * ( 3.0f - 2.0f * x ); };

	static const vec3_t faceAxis[6] = { { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 } };
	const float spread = tanf( DEG2RAD( gi_lampShadowFov * 0.5f ) );
	const int tile = (int)vk_devoShadow.lampTile;
	const int perRow = (int)vk_devoShadow.lampTilesPerRow;
	int views = 0;

	// which sides of a light's cube have something moving in them
	auto sidesOf = [&]( const vec3_t origin, float reach, bool itemsOnly ) -> int {
		int sides = 0;
		for ( const mover &m : movers ) {
			if ( itemsOnly && !m.pickup )
				continue;
			vec3_t d;
			VectorSubtract( m.centre, origin, d );
			if ( VectorLength( d ) > reach + m.radius )
				continue;
			for ( int f = 0; f < 6; f++ ) {
				const float *a = faceAxis[f];
				const float along = DotProduct( d, a );
				if ( along < -m.radius )
					continue;
				// the other two directions must fit inside the side's 96 degree view
				bool inside = true;
				for ( int k = 0; k < 3 && inside; k++ ) {
					if ( a[k] != 0.0f )
						continue;
					if ( fabsf( d[k] ) > Q_max( along, 0.0f ) * spread + m.radius * 1.42f )
						inside = false;
				}
				if ( inside )
					sides |= 1 << f;
			}
		}
		return sides;
	};

	// gives a light its shadow views; false when they don't fit any more
	auto addLight = [&]( const vec3_t origin, float reach, bool itemsOnly, float strength, int sides ) -> bool {
		int needed = 0;
		for ( int f = 0; f < 6; f++ )
			needed += ( sides >> f ) & 1;
		if ( gi_numLampShadows >= wanted || views + needed > maxViews )
			return false;
		giLampShadow &ls = gi_lampShadow[gi_numLampShadows++];
		VectorCopy( origin, ls.origin );
		ls.reach = reach;
		ls.strength = strength;
		for ( int f = 0; f < 6; f++ ) {
			ls.tile[f] = -1;
			if ( !( sides & ( 1 << f ) ) )
				continue;
			const int t = views;
			ls.tile[f] = t;

			viewParms_t &v = out[views++];
			Com_Memset( &v, 0, sizeof( v ) );
			// the tile, in the rows below the sun's cascades (viewports count from the bottom)
			const int x = ( t % perRow ) * tile;
			const int yTop = (int)vk_devoShadow.size + ( t / perRow ) * tile;
			v.viewportX = x;
			v.viewportY = (int)vk_devoShadow.height - yTop - tile;
			v.viewportWidth = v.viewportHeight = tile;
			v.scissorX = v.viewportX;
			v.scissorY = v.viewportY;
			v.scissorWidth = v.scissorHeight = tile;
			v.portalView = PV_NONE;
			v.fovX = v.fovY = gi_lampShadowFov;
			// looking out of the cube's side: forward, left and up as the game uses them
			vec3_t up = { 0, 0, 1 };
			if ( f >= 4 )
				VectorSet( up, 1, 0, 0 );
			VectorCopy( origin, v.ori.origin );
			VectorCopy( faceAxis[f], v.ori.axis[0] );
			CrossProduct( up, v.ori.axis[0], v.ori.axis[1] );
			CrossProduct( v.ori.axis[0], v.ori.axis[1], v.ori.axis[2] );
			VectorCopy( origin, v.pvsOrigin );
			v.zNear = 2.0f;
			v.devoShadow = 3 + t;
			v.devoShadowRange = reach;
			v.devoItemsOnly = itemsOnly ? qtrue : qfalse;
		}
		return true;
	};

	/*
	The lights that should have shadows now: the best few with something moving near
	them. Slots go first to those that already have one (fading in or at full), then to
	the ones on their way out, which keep theirs until they have faded, and only then
	to newcomers - so a light never vanishes because a newcomer took its place: one
	fades out while the other fades in after it.
	*/
	struct pick { int cand; int sides; int fade; };
	static std::vector<pick> picks;
	picks.clear();
	for ( size_t i = 0; i < cand.size() && (int)picks.size() < wanted; i++ ) {
		const int sides = sidesOf( cand[i].origin, cand[i].reach, cand[i].itemsOnly );
		if ( !sides )
			continue;
		pick p;
		p.cand = (int)i;
		p.sides = sides;
		p.fade = -1;
		picks.push_back( p );
	}
	// their fade entries (made before any pointers are taken: the list may grow)
	for ( pick &p : picks ) {
		const candidate &c = cand[p.cand];
		lampFade *f = fadeOf( c.origin );
		if ( !f ) {
			lampFade nf;
			VectorCopy( c.origin, nf.origin );
			nf.fade = 0.0f;
			nf.reach = c.reach;
			nf.itemsOnly = c.itemsOnly;
			nf.strength = 0.0f;
			nf.picked = false;
			fades.push_back( nf );
		}
	}
	for ( pick &p : picks ) {
		lampFade *f = fadeOf( cand[p.cand].origin );
		p.fade = (int)( f - fades.data() );
		f->picked = true;
	}
	auto fadeIn = [&]( const pick &p ) {
		const candidate &c = cand[p.cand];
		lampFade &f = fades[p.fade];
		const float reachOut = c.itemsOnly ? itemRange : range;
		// full strength within three quarters of the range, fading out towards its edge
		// (measured to the nearest point of the light's reach, as the selection does)
		const float byDistance = Com_Clamp( 0.0f, 1.0f, ( reachOut + c.reach - c.dist ) / ( reachOut * 0.25f ) );
		// right by the light its shadows come almost at once; further off they ease in
		const float closeness = Com_Clamp( 0.0f, 1.0f, 1.0f - c.dist / Q_max( 1.0f, c.reach ) );
		const float timeIn = fadeInTime + ( 0.15f - fadeInTime ) * closeness;
		const float next = Q_min( 1.0f, f.fade + dt / timeIn );
		if ( addLight( c.origin, c.reach, c.itemsOnly, byDistance * ease( next ), p.sides ) ) {
			f.fade = next;
			f.reach = c.reach;
			f.itemsOnly = c.itemsOnly;
			f.strength = byDistance;
		}
	};
	// a light the camera stands well within the reach of: its shadows must show now
	auto isClose = [&]( const pick &p ) {
		return cand[p.cand].dist < cand[p.cand].reach * 0.75f;
	};
	// 1. picked lights that already have their slot, and close newcomers
	for ( const pick &p : picks )
		if ( fades[p.fade].fade > 0.0f || isClose( p ) )
			fadeIn( p );
	// 2. lights no longer picked: they keep their slot while they fade out (also with
	// nothing moving near them any more - the fade also eases a near light's live part)
	for ( size_t i = 0; i < fades.size(); i++ ) {
		lampFade &f = fades[i];
		if ( f.picked || f.fade <= 0.0f )
			continue;
		f.fade = Q_max( 0.0f, f.fade - dt / fadeOutTime );
		if ( f.fade > 0.0f )
			addLight( f.origin, f.reach, f.itemsOnly, f.strength * ease( f.fade ), sidesOf( f.origin, f.reach, f.itemsOnly ) );
	}
	// 3. the other newcomers, in the slots left
	for ( const pick &p : picks )
		if ( fades[p.fade].fade <= 0.0f && !isClose( p ) )
			fadeIn( p );
	// forget the lights that have faded out completely
	for ( size_t i = 0; i < fades.size(); ) {
		if ( !fades[i].picked && fades[i].fade <= 0.0f ) {
			fades[i] = fades.back();
			fades.pop_back();
			continue;
		}
		i++;
	}
	return views;
}

// the lamp shadow masks of lightmap page 'page' (RGBA, size x size), one layer of
// four channels at a time, while they wait to be uploaded next to the lightmaps;
// NULL when there are none. The renderer stacks the layers in one image: layer 0 on
// top, layer 1 below (see R_LoadLightmaps).
const byte *R_DevoGI_LampMask( int page, int size, int layer )
{
	const bool liveMasks = gi_liveActive && gi_live.lampsBaked && size == gi_livePageSize;
	const bool lowMasks = gi_lowShadows && size == gi_maskPageSize;
	if ( !( liveMasks || lowMasks ) || gi_live.lampMask.empty() || page < 0 || size <= 0
		|| layer < 0 || layer >= gi_maskLayers )
		return NULL;
	const size_t pageBytes = (size_t)size * size * 4;
	const size_t layerBytes = gi_live.lampMask.size() / gi_maskLayers;
	if ( (size_t)( page + 1 ) * pageBytes > layerBytes )
		return NULL;
	return &gi_live.lampMask[layer * layerBytes + (size_t)page * pageBytes];
}

void R_DevoGI_FreeLampMasks( void )
{
	gi_live.lampMask.clear();
	gi_live.lampMask.shrink_to_fit();
	gi_lightDirMap.clear();
	gi_lightDirMap.shrink_to_fit();
	gi_live.lightDir.clear();
	gi_live.lightDir.shrink_to_fit();
}

int R_DevoGI_MaskLayers( void )
{
	return Com_Clampi( dgLiveLighting::maskLayersMin, dgLiveLighting::maskLayersMax, gi_maskLayers );
}

int R_DevoGI_MaskBands( void )
{
	return R_DevoGI_MaskLayers() + ( gi_dirBand ? 1 : 0 );
}

const byte *R_DevoGI_LightDirMap( int page, int size )
{
	const int want = gi_lowShadows ? gi_maskPageSize : gi_livePageSize;
	if ( !gi_dirBand || size != want || page < 0
		|| (size_t)( page + 1 ) * size * size * 4 > gi_lightDirMap.size() )
		return NULL;
	return &gi_lightDirMap[(size_t)page * size * size * 4];
}

/*
A live lamp's shape, for the shader: a glowing rectangle gets its edges (axis), so every
spot is lit by the whole rectangle - a long red strip lights the ceiling along its whole
length, not from one point in its middle - and a fire gets a soft core: it reaches much
further, while right at the flame it stays about as bright (see the fires in
DG_ExtractLights, DEVOGI_FIRE_CORE).
*/
static void R_DevoGI_LightShape( const dgFixture &fx, vkUniformLightEntry_t &e )
{
	Vector4Set( e.axis, 0.0f, 0.0f, 0.0f, 0.0f );
	if ( fx.halfU > 0.0f && fx.halfV > 0.0f ) {
		e.axis[0] = fx.axisU[0] * fx.halfU;
		e.axis[1] = fx.axisU[1] * fx.halfU;
		e.axis[2] = fx.axisU[2] * fx.halfU;
		e.axis[3] = fx.halfV;
	}
	if ( fx.shader == -2 )
		e.normal[3] += DG_FIRE_CORE * DG_FIRE_CORE;
}

void R_DevoGI_FillLights( const trRefdef_t *refdef, vkUniformLight_t *u )
{
	u->devo_blend_r1 = 0.0f;	// (unused)
	u->devo_mask_layers = (float)R_DevoGI_MaskLayers();
	u->devo_mask_bands = (float)R_DevoGI_MaskBands();
	u->devo_sun_dir[3] = 0.0f;
	u->devo_shadow_params[0] = 0.0f;
	// a low spec spot looks at the game's own lights (already in the list) and, added
	// below, the light sources throwing a character's shadow: they lead the list
	u->devo_far[0] = (float)u->num_lights;
	u->devo_far[1] = (float)u->num_lights;	// (the game's own lights: all there is so far)
	u->devo_far[2] = (float)r_devoGI_debugSkip->integer;	// (test switch, see r_devoGI_debugSkip)
	if ( !( gi_liveActive || gi_lowShadows ) || ( refdef->rdflags & RDF_NOWORLDMODEL ) || !tr.world )
		return;
	// the sun's own view only needs depth: no lighting there, and above all the shaders
	// must not read the shadow map while it is being drawn
	if ( backEnd.viewParms.devoShadow )
		return;
	const float shift = R_DevoGI_Shift() / 255.0f;	// lightmap units -> GPU colour

	if ( gi_lowShadows ) {
		// low spec: devo_sun_dir.w 2 tells the shader; the sun's colour is exactly what the
		// bake put into the lightmaps, so a character's shadow takes out just that
		if ( gi_live.hasSun ) {
			VectorCopy( gi_live.sunDir, u->devo_sun_dir );
			VectorScale( gi_live.sunRgb, shift, u->devo_sun_color );
		} else {
			VectorClear( u->devo_sun_color );
		}
		u->devo_sun_dir[3] = 2.0f;
	} else if ( gi_live.hasSun ) {
		VectorCopy( gi_live.sunDir, u->devo_sun_dir );
		u->devo_sun_dir[3] = 1.0f;
		VectorScale( gi_live.sunRgb, shift * Com_Clamp( 0.0f, 2.0f, r_devoGI_sunStrength->value ), u->devo_sun_color );
	} else {
		u->devo_sun_dir[3] = 1.0f;	// live lighting on, but no sun
		VectorClear( u->devo_sun_color );
	}
	// one lightmap step in GPU light: the shader rolls bright light off above 170 steps,
	// like the bake does (gi_shoulder), so live sun on top of bounce light doesn't clip
	u->devo_sun_color[3] = shift;
	// lamp tiers: the lamps' light and soft shadows are baked into the live layer, so on
	// lightmapped surfaces a live lamp only adds its highlights, inside its baked mask
	// (low spec: the masks only say where a character's shadow may take light out)
	u->devo_shadow_offset[3] = ( gi_live.lampsBaked || ( gi_lowShadows && gi_lowMasks ) ) ? 1.0f : 0.0f;
	// 2: the light sources' light on vertex-lit map models is baked as well (their vertex
	// colours, see R_DevoGI_PatchVertexColors), so the shader leaves those lamps out there
	if ( gi_live.lampsBaked && gi_vertexLampsBaked && !gi_lowShadows )
		u->devo_shadow_offset[3] = 2.0f;
	// how much the final gamma pass scales the picture up (overbright), so the shader knows
	// where on-screen white is and can roll the brightest live light off before it clips
	u->devo_shadow_offset[2] = (float)( 1 << tr.overbrightBits );

	// one pixel of the shadow image (the sun's cascades and the near-lamp tiles share it)
	if ( vk_devoShadow.active ) {
		u->devo_shadow_params[1] = 1.0f / (float)vk_devoShadow.width;
		u->devo_shadow_params[2] = 1.0f / (float)vk_devoShadow.height;
	}

	// near-lamp shadows drawn this frame (see R_DevoGI_LampShadowViews): their tiles and
	// matrices; the lights themselves get their slot in the list further down
	int lampSlots = 0;
	if ( vk_devoShadow.active ) {
		const float tileWorld = 2.0f * tanf( DEG2RAD( gi_lampShadowFov * 0.5f ) ) / (float)vk_devoShadow.lampTile;
		for ( int k = 0; k < gi_numLampShadows; k++ ) {
			const giLampShadow &ls = gi_lampShadow[k];
			float tiles[6];
			for ( int f = 0; f < 6; f++ ) {
				const int t = ls.tile[f];
				tiles[f] = ( t >= 0 && gi_lampShadowValid[t] ) ? (float)t : -1.0f;
				if ( tiles[f] >= 0.0f )
					Com_Memcpy( u->devo_lamp_shadow_mvp[t], gi_lampShadowMvp[t], sizeof( gi_lampShadowMvp[t] ) );
			}
			float *sides = u->devo_lamp_shadow[k * 2], *more = u->devo_lamp_shadow[k * 2 + 1];
			sides[0] = tiles[0]; sides[1] = tiles[1]; sides[2] = tiles[2]; sides[3] = tiles[3];
			more[0] = tiles[4]; more[1] = tiles[5];
			// lookups pushed off the surface by one and a half shadow pixels, which grow
			// with the distance from the light
			more[2] = tileWorld * 1.5f;
			more[3] = ls.strength;	// how strongly this light's live part shows (fade)
		}
		lampSlots = gi_numLampShadows;
		u->devo_lamp_shadow_params[0] = (float)lampSlots;
		u->devo_lamp_shadow_params[1] = (float)vk_devoShadow.lampTile / (float)vk_devoShadow.width;
		u->devo_lamp_shadow_params[2] = (float)vk_devoShadow.lampTile / (float)vk_devoShadow.height;
		u->devo_lamp_shadow_params[3] = (float)vk_devoShadow.lampTilesPerRow;
	}
	// the slot of the light at 'origin', or -1 (light entries carry it in origin.w)
	auto lampSlot = [&]( const vec3_t origin ) -> int {
		for ( int k = 0; k < lampSlots; k++ )
			if ( DistanceSquared( origin, gi_lampShadow[k].origin ) < 0.01f )
				return k;
		return -1;
	};
	// the game's own lights (sabers, blaster bolts) are already in the list
	for ( uint32_t i = 0; i < u->num_lights; i++ ) {
		const int k = lampSlot( u->light[i].origin );
		if ( k >= 0 )
			u->light[i].origin[3] = 1000.0f * ( k + 1 );
	}

	// the sun's real-time shadow maps, when the cascades in use have been drawn
	const bool sunFar = r_devoGI_sunShadowFar->integer != 0 || R_DevoFullRender_Active();
	if ( gi_shadowValid[0] && ( gi_shadowValid[1] || !sunFar ) && ( r_devoGI_sunShadow->integer || R_DevoFullRender_Active() ) && gi_live.hasSun ) {
		Com_Memcpy( u->devo_shadow_mvp0, gi_shadowMvp[0], sizeof( gi_shadowMvp[0] ) );
		if ( sunFar ) {
			Com_Memcpy( u->devo_shadow_mvp1, gi_shadowMvp[1], sizeof( gi_shadowMvp[1] ) );
		} else {
			// no coarse cascade: a matrix that puts every spot far outside it, so the
			// shader skips its lookups and the sharp one fades into the bake
			Com_Memset( u->devo_shadow_mvp1, 0, sizeof( gi_shadowMvp[1] ) );
			u->devo_shadow_mvp1[12] = 10.0f;
			u->devo_shadow_mvp1[15] = 1.0f;
		}
		u->devo_shadow_params[0] = 1.0f;
		u->devo_shadow_params[3] = 0.85f;	// start blending to the next cascade here
		// push lookups off the surface by about one and a half pixels (no "acne")
		u->devo_shadow_offset[0] = gi_shadowTexelWorld[0] * 1.5f;
		u->devo_shadow_offset[1] = gi_shadowTexelWorld[1] * 1.5f;
	}

	const int maxLights = (int)ARRAY_LEN( u->light );
	const int room = maxLights - (int)u->num_lights;
	if ( room <= 0 )
		return;

	/*
	Low spec: no live light at all. In go the light sources with a character's shadow
	view (the shader takes their baked light out where a character blocks it) and the
	few strongest light sources around the camera, whose baked light the shader turns
	per pixel to the surfaces' normal maps - the bumps that high spec's live light
	shows, at the brightness the bake gave. All of them need a mask: it says where
	their baked light is.
	*/
	if ( gi_lowShadows ) {
		if ( !gi_lowMasks )
			return;
		auto addFixture = [&]( const dgFixture &fx, int slot ) {
			if ( fx.maskChannel < 0 || fx.maskChannel >= R_DevoGI_MaskLayers() * 4 || (int)u->num_lights >= maxLights )
				return;
			vkUniformLightEntry_t &e = u->light[u->num_lights++];
			VectorCopy( fx.origin, e.origin );
			const bool area = fx.halfU > 0 || fx.halfV > 0;
			e.origin[3] = ( area ? 1.0f : 2.0f ) + 10.0f * ( fx.maskChannel + 1 ) + ( slot >= 0 ? 1000.0f * ( slot + 1 ) : 0.0f );
			VectorScale( fx.rgb, shift, e.color );
			e.radius = fx.reach;
			VectorCopy( fx.normal, e.normal );
			e.normal[3] = 16.0f + 4.0f * fx.halfU * fx.halfV / (float)M_PI;
			R_DevoGI_LightShape( fx, e );
		};
		std::vector<char> added( gi_live.fixtures.size(), 0 );
		for ( int k = 0; k < lampSlots; k++ ) {
			for ( size_t f = 0; f < gi_live.fixtures.size(); f++ ) {
				if ( DistanceSquared( gi_live.fixtures[f].origin, gi_lampShadow[k].origin ) < 0.01f ) {
					addFixture( gi_live.fixtures[f], k );
					added[f] = 1;
					break;
				}
			}
		}
		// the strongest few around the camera, for the normal maps (a bake with the light's
		// direction draws the bumps from that, for every light at once: none needed)
		const int bumpLights = gi_dirBand ? 0 : 4;
		static std::vector<std::pair<float, int>> closeBy;
		closeBy.clear();
		for ( size_t f = 0; f < gi_live.fixtures.size(); f++ ) {
			const dgFixture &fx = gi_live.fixtures[f];
			if ( added[f] || fx.maskChannel < 0 )
				continue;
			const float d2 = DistanceSquared( fx.origin, refdef->vieworg );
			if ( d2 > fx.reach * fx.reach )
				continue;
			const float power = Q_max( fx.rgb[0], Q_max( fx.rgb[1], fx.rgb[2] ) );
			closeBy.push_back( std::make_pair( power / ( d2 + 128.0f * 128.0f ), (int)f ) );
		}
		if ( (int)closeBy.size() > bumpLights ) {
			std::nth_element( closeBy.begin(), closeBy.begin() + bumpLights, closeBy.end(),
				[]( const std::pair<float, int> &a, const std::pair<float, int> &b ) { return a.first > b.first; } );
			closeBy.resize( bumpLights );
		}
		for ( const auto &n : closeBy )
			addFixture( gi_live.fixtures[n.second], -1 );
		u->devo_far[0] = (float)u->num_lights;
		return;
	}

	static std::vector<std::pair<float, int>> cand;
	cand.clear();
	for ( int i = 0; i < (int)gi_live.fixtures.size(); i++ ) {
		const dgFixture &fx = gi_live.fixtures[i];
		vec3_t d;
		VectorSubtract( fx.origin, refdef->vieworg, d );
		const float d2 = DotProduct( d, d );
		// which lamps are live depends on where the camera is, not where it looks: a
		// lamp chosen by the view frustum switched on as the player turned round a corner
		// and its corridor came into view (a pop). Lamps behind the camera keep their
		// place, and the strongest for their distance win
		if ( !DG_FixtureInPVS( refdef->vieworg, fx ) )
			continue;	// in a part of the map the camera can't see (any part of the lamp)
		const float power = Q_max( fx.rgb[0], Q_max( fx.rgb[1], fx.rgb[2] ) );
		float score = power / ( d2 + 128.0f * 128.0f );
		/*
		With more lamps around than the list holds, the ones at the edge of the ranking
		swapped in and out as the camera moved. A lamp already in the list keeps a clear
		lead, so it doesn't flip back and forth.
		*/
		if ( i < (int)gi_lightPicked.size() && gi_lightPicked[i] )
			score *= 2.0f;
		/*
		Coloured lamps first. A coloured lamp is drawn live in full - none of its light is
		baked - so leaving it out of the list switches its whole light off, while a baked
		lamp left out only loses its highlight. Maps with many of them (ffa5: 124 of 293,
		the lava among them) had more in reach than the list held, and the ones at the
		edge of the ranking - big lava lamps, ranked from their far-off middle - dropped in
		and out as the player walked: a patch of red light came and went.
		*/
		if ( gi_live.lampsBaked && DG_FixtureColored( fx ) )
			score *= 1e8f;	// (a factor, not a sum: their own order stays)
		// a lamp throwing the shadows of what moves this frame is always in the list: its
		// shadow is drawn only through its entry here (players' and items' shadows vanished
		// when coloured lamps further away took their places)
		if ( lampSlot( fx.origin ) >= 0 )
			score += 1e30f;
		cand.push_back( std::make_pair( score, i ) );
	}
	if ( (int)cand.size() > room ) {
		std::nth_element( cand.begin(), cand.begin() + room, cand.end(),
			[]( const std::pair<float, int> &a, const std::pair<float, int> &b ) { return a.first > b.first; } );
		cand.resize( room );
	}

	/*
	Fading. Which lights are in the list changes as the player moves (one turns away
	from the view, a wall or a door cuts it from the visible part of the map, a nearer
	one takes its place), and a light switching on or off at once is a pop. So every
	light fades in when it joins the list and fades out when it leaves it, keeping its
	place while it does. Worked out once a frame, in the main view.
	*/
	const size_t numFixtures = gi_live.fixtures.size();
	if ( gi_lightFade.size() != numFixtures ) {
		gi_lightFade.assign( numFixtures, 0.0f );
		gi_lightPicked.assign( numFixtures, 0 );
	}
	/*
	A cubemap (the room's reflection) is drawn once, while the map loads, in the very
	first frames: with the fade, every map lamp was still nearly dark in it and only the
	game's own lights (sabers, shots) showed in the reflections. A cubemap view takes its
	lamps at full strength and leaves the fading of the game's view alone.
	*/
	const bool cubeView = backEnd.viewParms.targetCube != nullptr;
	if ( backEnd.viewParms.portalView == PV_NONE && !cubeView ) {
		const int nowMs = ri.Milliseconds();
		const float dt = Com_Clamp( 0.0f, 0.1f, ( nowMs - gi_lightFadeMs ) / 1000.0f );
		gi_lightFadeMs = nowMs;
		std::fill( gi_lightPicked.begin(), gi_lightPicked.end(), (char)0 );
		for ( const auto &c : cand )
			gi_lightPicked[c.second] = 1;
		const float fadeTime = 1.0f;	// seconds: gentle, a lamp never seems to switch on
		for ( size_t i = 0; i < numFixtures; i++ )
			gi_lightFade[i] = gi_lightPicked[i] ? Q_min( 1.0f, gi_lightFade[i] + dt / fadeTime )
				: Q_max( 0.0f, gi_lightFade[i] - dt / fadeTime );
	}
	/*
	r_devoGI_lampLog 1: writes devogi_lamps.log (next to the game) - every lamp that joins
	or leaves the live list, and every change of the lamps throwing the shadows of what
	moves, with where the camera was. To find a lamp that switches on and off.
	*/
	{
		static cvar_t *lampLog = ri.Cvar_Get( "r_devoGI_lampLog", "0", CVAR_TEMP, "DevoGI: log the lamps joining and leaving the live list and the near-lamp shadow slots to devogi_lamps.log (1 = on)" );
		static std::vector<char> loggedPicked;
		static std::vector<std::array<float, 4>> loggedSlots;
		if ( lampLog->integer && backEnd.viewParms.portalView == PV_NONE && !cubeView ) {
			FILE *lf = fopen( "devogi_lamps.log", "a" );
			if ( lf ) {
				const float *cam = refdef->vieworg;
				if ( loggedPicked.size() != numFixtures ) {
					loggedPicked.assign( numFixtures, 0 );
					fprintf( lf, "---- log start: %d lamps on the map, list room %d, %d candidates in vis\n", (int)numFixtures, room, (int)cand.size() );
				}
				for ( size_t i = 0; i < numFixtures; i++ ) {
					if ( loggedPicked[i] == gi_lightPicked[i] )
						continue;
					const dgFixture &fx = gi_live.fixtures[i];
					const bool vis = DG_FixtureInPVS( cam, fx );
					fprintf( lf, "%8d cam %6.0f %6.0f %6.0f  lamp %4d %s  at %6.0f %6.0f %6.0f  dist %5.0f  rgb %.3g %.3g %.3g  reach %.0f  size %.0fx%.0f  channel %d  shader %d  %s\n",
						ri.Milliseconds(), cam[0], cam[1], cam[2], (int)i, gi_lightPicked[i] ? "JOINS" : "LEAVES",
						fx.origin[0], fx.origin[1], fx.origin[2], Distance( fx.origin, cam ), fx.rgb[0], fx.rgb[1], fx.rgb[2], fx.reach,
						2.0f * fx.halfU, 2.0f * fx.halfV, fx.maskChannel, fx.shader,
						gi_lightPicked[i] ? "" : ( vis ? "(still in vis: ranked out)" : "(out of vis)" ) );
					loggedPicked[i] = gi_lightPicked[i];
				}
				// the shadow slots
				std::vector<std::array<float, 4>> slots;
				for ( int k = 0; k < lampSlots; k++ )
					slots.push_back( { gi_lampShadow[k].origin[0], gi_lampShadow[k].origin[1], gi_lampShadow[k].origin[2], 0.0f } );
				bool changed = slots.size() != loggedSlots.size();
				for ( size_t k = 0; !changed && k < slots.size(); k++ )
					changed = slots[k][0] != loggedSlots[k][0] || slots[k][1] != loggedSlots[k][1] || slots[k][2] != loggedSlots[k][2];
				if ( changed ) {
					fprintf( lf, "%8d cam %6.0f %6.0f %6.0f  shadow slots now:", ri.Milliseconds(), cam[0], cam[1], cam[2] );
					for ( int k = 0; k < lampSlots; k++ ) {
						int idx = -1;
						for ( size_t f = 0; f < numFixtures && idx < 0; f++ )
							if ( DistanceSquared( gi_live.fixtures[f].origin, gi_lampShadow[k].origin ) < 0.01f )
								idx = (int)f;
						const int ch = idx >= 0 ? gi_live.fixtures[idx].maskChannel : -2;
						fprintf( lf, "  [lamp %d channel %d strength %.2f]", idx, ch, gi_lampShadow[k].strength );
					}
					fprintf( lf, "\n" );
					loggedSlots = slots;
				}
				fclose( lf );
			}
		} else if ( !lampLog->integer && !loggedPicked.empty() ) {
			loggedPicked.clear();
			loggedSlots.clear();
		}
	}

	// the ones fading out keep their place while there is room
	for ( size_t i = 0; !cubeView && i < numFixtures && (int)cand.size() < room; i++ )
		if ( !gi_lightPicked[i] && gi_lightFade[i] > 0.0f )
			cand.push_back( std::make_pair( 0.0f, (int)i ) );
	// the lamps throwing a character's shadow lead the list (after the game's own lights)
	std::stable_partition( cand.begin(), cand.end(),
		[]( const std::pair<float, int> &c ) { return c.first >= 1e29f; } );

	for ( const auto &c : cand ) {
		const dgFixture &fx = gi_live.fixtures[c.second];
		const float fade = cubeView ? 1.0f : gi_lightFade[c.second] * gi_lightFade[c.second] * ( 3.0f - 2.0f * gi_lightFade[c.second] );
		if ( fade <= 0.0f )
			continue;	// joins the list this frame: starts dark
		vkUniformLightEntry_t &e = u->light[u->num_lights++];
		VectorCopy( fx.origin, e.origin );
		const bool area = fx.halfU > 0 || fx.halfV > 0;
		e.origin[3] = area ? 1.0f : 2.0f;	// light type: 1 = glowing surface, 2 = shines everywhere
		// a coloured lamp (types 4 and 5): high spec draws it live in full, it isn't baked
		if ( gi_live.lampsBaked && DG_FixtureColored( fx ) )
			e.origin[3] += 3.0f;
		// lamp tiers: its channel in the baked lamp shadow masks, as type + 10 * ( channel + 1 )
		if ( gi_live.lampsBaked && fx.maskChannel >= 0 && fx.maskChannel < R_DevoGI_MaskLayers() * 4 )
			e.origin[3] += 10.0f * ( fx.maskChannel + 1 );
		// near-lamp shadows: its slot, as + 1000 * ( slot + 1 )
		const int slot = lampSlot( fx.origin );
		if ( slot >= 0 ) {
			e.origin[3] += 1000.0f * ( slot + 1 );
			u->devo_far[0] = (float)u->num_lights;	// (they come first: all of them so far)
		}
		VectorScale( fx.rgb, shift * fade, e.color );
		e.radius = fx.reach;
		VectorCopy( fx.normal, e.normal );
		// a glowing rectangle seen from close by: its light spreads over its area, like
		// a disc of the same size (this keeps the light finite right at the lamp)
		e.normal[3] = 16.0f + 4.0f * fx.halfU * fx.halfV / (float)M_PI;
		R_DevoGI_LightShape( fx, e );
	}
}

/*
===========================================================================
R_DevoGI_PatchVertexColors

Copies the baked vertex colours into the loaded map data, right before the
renderer builds its surfaces from it (called from RE_LoadWorldMap_Actual), and
moves the surfaces that got their own lightmap spot (see dgLightmapMove).
===========================================================================
*/

void R_DevoGI_PatchVertexColors( byte *fileBase, const dheader_t *header )
{
	// surfaces that shared a lightmap spot with another one, or get more detail, move
	DG_ApplyLightmapMoves( fileBase, gi_lightmapMoves );
	// round walls made of flat faces shade smoothly, as in the bake
	if ( gi_smoothMapNormals )
		DG_SmoothMapNormals( fileBase );
	gi_smoothMapNormals = false;
	gi_lightmapMoves.clear();
	gi_lightmapMoves.shrink_to_fit();

	const lump_t &lv = header->lumps[LUMP_DRAWVERTS];
	const int numVerts = lv.filelen / (int)sizeof( mapVert_t );
	if ( gi_vertexColors.size() == (size_t)numVerts * 4 ) {
		mapVert_t *dv = (mapVert_t *)( fileBase + lv.fileofs );
		for ( int v = 0; v < numVerts; v++ ) {
			dv[v].color[0][0] = gi_vertexColors[(size_t)v * 4 + 0];
			dv[v].color[0][1] = gi_vertexColors[(size_t)v * 4 + 1];
			dv[v].color[0][2] = gi_vertexColors[(size_t)v * 4 + 2];
		}
	}
	gi_vertexColors.clear();
	gi_vertexColors.shrink_to_fit();

	/*
	High spec: map models lit per vertex (ships, crates, pipes) get the same split as
	players - their vertex colour becomes the bounce light from the light probes, seen
	in the direction the vertex faces, and the sun and the light sources are drawn live
	on top with their real-time shadows (see USE_LIGHT_VERTEX in gen_frag). Their baked
	vertex colours hold the sun already, so drawing it live there would only double it,
	and moving things could never shadow them.
	When the bake kept these models' light without the sun (dgResult::vertexLamps),
	that is their vertex colour instead: the probes blend in the light of the room
	behind a wall (a panel by a red-lit room glowed red), and the light sources drawn
	live have no lamp masks there to stop them at walls. It holds the light sources
	with their baked soft shadows and the bounce light, traced from each vertex, so
	the shader leaves the light sources out on these surfaces; the sun stays live.
	*/
	const bool withLamps = gi_vertexLamps.size() == (size_t)numVerts * 3;
	if ( gi_liveActive ) {
		const lump_t &ls = header->lumps[LUMP_SURFACES];
		const dsurface_t *ds = (const dsurface_t *)( fileBase + ls.fileofs );
		const int numSurfs = ls.filelen / (int)sizeof( dsurface_t );
		mapVert_t *dv = (mapVert_t *)( fileBase + lv.fileofs );
		int relit = 0;
		for ( int s = 0; s < numSurfs; s++ ) {
			if ( LittleLong( ds[s].lightmapNum[0] ) != LIGHTMAP_BY_VERTEX )
				continue;
			const int first = LittleLong( ds[s].firstVert ), count = LittleLong( ds[s].numVerts );
			for ( int v = first; v < first + count && v >= 0 && v < numVerts; v++ ) {
				if ( withLamps ) {
					for ( int k = 0; k < 3; k++ )
						dv[v].color[0][k] = gi_vertexLamps[(size_t)v * 3 + k];
					relit++;
					continue;
				}
				vec3_t n = { LittleFloat( dv[v].normal[0] ), LittleFloat( dv[v].normal[1] ), LittleFloat( dv[v].normal[2] ) };
				if ( VectorNormalize( n ) < 0.5f )
					VectorSet( n, 0, 0, 1 );
				// a little in front of the vertex, so a model sunk into a wall still finds air
				vec3_t p;
				for ( int k = 0; k < 3; k++ )
					p[k] = LittleFloat( dv[v].xyz[k] ) + n[k] * 4.0f;
				float cube[6][3], sunVis;
				if ( !R_DevoGI_ProbeCube( p, false, cube, &sunVis ) )
					continue;
				// the ambient cube seen from the vertex's normal
				for ( int k = 0; k < 3; k++ ) {
					const float c = n[0] * n[0] * cube[n[0] > 0 ? 0 : 1][k]
								  + n[1] * n[1] * cube[n[1] > 0 ? 2 : 3][k]
								  + n[2] * n[2] * cube[n[2] > 0 ? 4 : 5][k];
					dv[v].color[0][k] = (byte)Com_Clampi( 0, 255, (int)( c + 0.5f ) );
				}
				relit++;
			}
		}
		if ( relit )
			ri.Printf( PRINT_DEVELOPER, "DevoGI: %d map model vertices take their light without the sun from %s\n", relit, withLamps ? "the bake" : "the probes" );
		gi_vertexLampsBaked = withLamps;
	}
	gi_vertexLamps.clear();
	gi_vertexLamps.shrink_to_fit();
}

/*
===========================================================================
DevoLights - the map's own light sources

R_DevoLights_Extract finds them once per map (devogi_core.cpp does the
work); the bake uses them, and so do the preview and the list below.
===========================================================================
*/

void R_DevoLights_Extract( const char *mapName, const byte *fileBase, const dheader_t *header )
{
	(void)header;	// the core reads the header from the start of the file
	DG_SetHost( &gi_host );
	if ( r_devoGI && r_devoGI->integer && R_DevoGI_IsRend2Map( mapName ) ) {
		DG_ExtractLights( mapName, NULL, R_DevoGI_Settings() );	// no lights: nothing for DevoGI to do
		return;
	}
	DG_ExtractLights( mapName, fileBase, R_DevoGI_Settings() );
}

/*
Live preview (r_devoLights 1): adds the nearest and brightest map lights that
the camera can see as the renderer's ordinary dynamic lights. No shadows yet -
this is a preview of where the real-time lighting work is heading.
*/
void R_DevoLights_AddToScene( const vec3_t viewOrg, int freeSlots )
{
	const int numLights = DG_NumLights();
	if ( !r_devoLights || !r_devoLights->integer || !numLights || freeSlots <= 0 )
		return;
	const int maxLights = Q_min( freeSlots, Com_Clampi( 0, 64, r_devoLights_max->integer ) );
	if ( maxLights <= 0 )
		return;

	const float rangeScale = Q_max( 0.05f, r_devoLights_range->value );
	std::vector<std::pair<float, int>> cand;
	cand.reserve( 256 );
	dgLightInfo lt;
	for ( int i = 0; i < numLights; i++ ) {
		DG_GetLight( i, lt );
		vec3_t d;
		VectorSubtract( lt.origin, viewOrg, d );
		const float dist2 = DotProduct( d, d );
		const float reach = lt.radius * rangeScale * 1.5f;
		if ( dist2 > reach * reach )
			continue;
		if ( !R_inPVS( viewOrg, lt.origin, NULL ) )
			continue;	// in a part of the map the camera can't see
		cand.push_back( std::make_pair( lt.photons / ( dist2 + 128.0f * 128.0f ), i ) );
	}
	if ( (int)cand.size() > maxLights ) {
		std::nth_element( cand.begin(), cand.begin() + maxLights, cand.end(),
			[]( const std::pair<float, int> &a, const std::pair<float, int> &b ) { return a.first > b.first; } );
		cand.resize( maxLights );
	}

	const float intensity = Q_max( 0.0f, r_devoLights_intensity->value );
	for ( const auto &c : cand ) {
		DG_GetLight( c.second, lt );
		RE_AddLightToScene( lt.origin, lt.radius * rangeScale, lt.color[0] * intensity, lt.color[1] * intensity, lt.color[2] * intensity );
	}
}

// console command "devolights": lists the sun and the strongest lights of the current map
void R_DevoLights_List_f( void )
{
	const int numLights = DG_NumLights();
	const char *map = DG_LightsMapName();
	ri.Printf( PRINT_ALL, "DevoLights for %s: %d lights\n", map && map[0] ? map : "(no map)", numLights );

	float dir[3], color[3], intensity;
	if ( DG_GetSun( dir, color, &intensity ) )
		ri.Printf( PRINT_ALL, "  sun: dir ( %.2f %.2f %.2f ) colour ( %.2f %.2f %.2f ) intensity %.0f\n",
			dir[0], dir[1], dir[2], color[0], color[1], color[2], intensity );
	else
		ri.Printf( PRINT_ALL, "  sun: none\n" );

	std::vector<dgLightInfo> lights( numLights );
	std::vector<int> order( numLights );
	for ( int i = 0; i < numLights; i++ ) {
		DG_GetLight( i, lights[i] );
		order[i] = i;
	}
	std::sort( order.begin(), order.end(), [&]( int a, int b ) { return lights[a].photons > lights[b].photons; } );
	const int show = Q_min( 30, numLights );
	for ( int k = 0; k < show; k++ ) {
		const dgLightInfo &lt = lights[order[k]];
		ri.Printf( PRINT_ALL, "  %3d: ( %6.0f %6.0f %6.0f ) radius %5.0f colour ( %.2f %.2f %.2f )\n",
			order[k], lt.origin[0], lt.origin[1], lt.origin[2], lt.radius, lt.color[0], lt.color[1], lt.color[2] );
	}
	if ( numLights > show )
		ri.Printf( PRINT_ALL, "  ... %d more\n", numLights - show );
}
