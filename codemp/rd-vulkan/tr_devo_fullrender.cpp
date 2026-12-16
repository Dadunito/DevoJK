/*
===========================================================================
DevoJK: fullrender, a single picture at the highest quality the renderer can make.

"fullrender image" draws the current view once with everything turned up as far as
it goes, whatever the player's settings say, and saves it as screenshots/render_<date>.jpg:

  - the window's full size, even when the game draws smaller (r_resolutionScale)
  - "fullrender spots x y z yaw ..." does the same at several places in one go: one
    restart in, a picture at each place, one restart out
  - the most anti-aliasing samples the graphics card offers, within a fifth of its memory
  - the sharpest sun shadows with the far range on, and every near light's shadow
  - ray-traced reflections at a ray per pixel, four times the reach, the least blur
  - the sharpest texture filtering the card offers
  - motion blur with 64 samples, and a light ambient occlusion (GTAO)

Some of these need the renderer's images rebuilt at another size, which only a video
restart does. So the command never touches a setting: it sets one temporary flag,
r_fullRender, that is never saved to the config, and restarts the video. The renderer
that starts sees the flag, takes it down at once and remembers the picture itself; until
the picture is written it picks its own highest values in place of the settings (see
R_DevoFullRender_Active and where it is asked). Then the video restarts again, back to
exactly what the player had. Whatever goes wrong half-way (an error, a crash), the next
start is the player's own.

The game stands still for a few seconds while this happens (longer on weak graphics
cards): a frame with everything maxed is slow on purpose.
===========================================================================
*/

#include "tr_local.h"

#include <time.h>

// how many frames of the map are drawn before the picture is taken: effects that look
// at the frame before (motion blur, the reflections' blend over frames) need a few
#define FULLRENDER_WARMUP_FRAMES	8
// and at least this long after the restart, so the console's last lines (the map's
// load messages along its top edge) have faded; the console's own setting adds to it
#define FULLRENDER_SETTLE_MS		1000
// "fullrender spots": after the camera jumps to a place, the game can stall for a moment
// (the maxed frames are slow, new parts of the map come into view), so each place gets
// more frames and more time before its picture
#define FULLRENDER_SPOT_FRAMES		24
#define FULLRENDER_SPOT_SETTLE_MS	3000
// give up and restore the player's view when no picture came after this long (the map
// was left, or never loaded)
#define FULLRENDER_GIVE_UP_MS		120000

static cvar_t *r_fullRender;		// 1 while a picture is being made (temporary, never saved)
static cvar_t *r_fullRenderCmd;		// the restart, run through the command buffer (see Restart)
static cvar_t *r_fullRenderSpots;	// "fullrender spots": the places, carried over the restart

// "fullrender spots": up to this many places in one go
#define FULLRENDER_MAX_SPOTS		32

static struct {
	qboolean	active;			// this renderer was started for a picture
	qboolean	restoreNow;		// the renderer started again without the restore (after an error)
	int			startMs;		// when it was started
	int			worldFrames;	// frames that drew the map since then
	qboolean	worldThisFrame;	// this frame drew the map
	qboolean	shotQueued;		// the picture is being written at the end of this frame
	qboolean	done;			// it was written: restore (or go to the next spot) at the next frame
	char		name[MAX_OSPATH];

	// "fullrender spots": the places (x y z yaw, as setviewpos takes them) and which is next
	float		spots[FULLRENDER_MAX_SPOTS][4];
	int			numSpots;
	int			spot;
	qboolean	moved;			// the camera was sent to the current spot
	char		written[FULLRENDER_MAX_SPOTS][MAX_QPATH];	// the files, printed after the last
} fullRender;

/*
=============
R_DevoFullRender_Restart

Restarts the video from the command buffer. The renderer can't restart itself from
inside its own functions (it is shut down by the restart), so the restart is handed to
vstr, which queues it to run after the current command or frame is finished.
=============
*/
static void R_DevoFullRender_Restart( void )
{
	ri.Cvar_Set( "r_fullRenderCmd", "vid_restart" );
	ri.Cmd_ExecuteString( "vstr r_fullRenderCmd\n" );
}

// stops making a picture and brings back the player's own settings
static void R_DevoFullRender_Finish( void )
{
	fullRender.active = qfalse;
	fullRender.restoreNow = qfalse;
	R_DevoFullRender_Restart();
}

// the bigger shadow maps chosen by R_DevoFullRender_PlanMemory (0 = keep the player's own)
static uint32_t fullSunShadow, fullLampShadow;

/*
=============
R_DevoFullRender_f

The console command. "fullrender image" makes one picture; more kinds of output can
be added as further arguments.
=============
*/
void R_DevoFullRender_f( void )
{
	const char *kind = ri.Cmd_Argc() >= 2 ? ri.Cmd_Argv( 1 ) : "";
	const qboolean spots = !Q_stricmp( kind, "spots" ) ? qtrue : qfalse;
	const int numbers = ri.Cmd_Argc() - 2;
	if ( Q_stricmp( kind, "image" ) && !( spots && numbers >= 4 && numbers % 4 == 0 && numbers / 4 <= FULLRENDER_MAX_SPOTS ) ) {
		ri.Printf( PRINT_ALL, "usage: fullrender image\n"
			"       fullrender spots x y z yaw [x y z yaw ...]\n"
			"  image: saves the current view at the highest quality and the window's full\n"
			"         size, as screenshots/render_<date>.jpg. Your settings are not changed.\n"
			"  spots: the same for each place given (as setviewpos takes them, up to %i),\n"
			"         all in one go; needs cheats (devmap)\n", FULLRENDER_MAX_SPOTS );
		return;
	}
	if ( fullRender.active ) {
		ri.Printf( PRINT_ALL, "fullrender: a picture is already being made\n" );
		return;
	}
	if ( !tr.world ) {
		ri.Printf( PRINT_ALL, "fullrender: load a map first\n" );
		return;
	}
	// the places go over the restart in a temporary cvar, the renderer is reloaded by it
	char list[MAX_STRING_CHARS] = { 0 };
	if ( spots ) {
		for ( int i = 2; i < ri.Cmd_Argc(); i++ ) {
			Q_strcat( list, sizeof( list ), ri.Cmd_Argv( i ) );
			Q_strcat( list, sizeof( list ), " " );
		}
	}
	ri.Cvar_Set( "r_fullRenderSpots", list );

	ri.Printf( PRINT_ALL, "fullrender: making the picture%s, the game pauses...\n", spots ? "s" : "" );
	ri.Cvar_Set( "r_fullRender", "1" );
	R_DevoFullRender_Restart();
}

/*
=============
R_DevoFullRender_Register

Called while the renderer starts. Reads whether this start is the one for a picture,
or whether a picture was cut short (then the next frame restores the player's view).
=============
*/
void R_DevoFullRender_Register( void )
{
	r_fullRender = ri.Cvar_Get( "r_fullRender", "0", CVAR_TEMP, "Set by the fullrender command while it makes a picture (temporary, never saved; don't set it by hand)" );
	r_fullRenderCmd = ri.Cvar_Get( "r_fullRenderCmd", "", CVAR_TEMP, "Used by the fullrender command" );
	r_fullRenderSpots = ri.Cvar_Get( "r_fullRenderSpots", "", CVAR_TEMP, "Used by the fullrender command" );

	if ( r_fullRender->integer ) {
		// The flag is taken down at once: whatever happens next (an error while the
		// bigger images are made, a crash, the player leaving), the next start is the
		// player's own. The picture is remembered here, in the renderer, instead.
		ri.Cvar_Set( "r_fullRender", "0" );
		Com_Memset( &fullRender, 0, sizeof( fullRender ) );
		fullRender.active = qtrue;
		fullRender.startMs = ri.Milliseconds();
		fullSunShadow = fullLampShadow = 0;

		// "fullrender spots": read the places, then clear them like the flag
		const char *p = r_fullRenderSpots->string;
		while ( fullRender.numSpots < FULLRENDER_MAX_SPOTS ) {
			float *spot = fullRender.spots[fullRender.numSpots];
			int read = 0;
			for ( ; read < 4; read++ ) {
				const char *token = COM_ParseExt( &p, qfalse );
				if ( !token[0] )
					break;
				spot[read] = atof( token );
			}
			if ( read < 4 )
				break;
			fullRender.numSpots++;
		}
		ri.Cvar_Set( "r_fullRenderSpots", "" );
	}
	else if ( fullRender.active ) {
		// Started again while a picture was being made, without a video restart (the
		// map failed to load, the server dropped): still at the picture's size, so
		// restart to the player's own view at the next frame.
		fullRender.restoreNow = qtrue;
	}
}

/*
=============
R_DevoFullRender_PlanMemory

Called from vk_initialize with the picture's size and the most anti-aliasing samples the
card has. Picks the shadow map sizes and the anti-aliasing so that what fullrender adds
stays within a fifth of the graphics memory: the map's own textures, bake and rays still
need the rest (vjun3 ran out of it when the picture was three times the window size).

The memory counted: on a card with its own memory, its largest local pool; on one that
shares the computer's memory (integrated graphics), the largest pool overall, which is
the shared one (the card's own part there is only a few hundred MB).

Half of the budget may go to shadows, the rest to anti-aliasing.
=============
*/
void R_DevoFullRender_PlanMemory( uint32_t width, uint32_t height, uint32_t maxImageSide, VkSampleCountFlags *samples )
{
	VkPhysicalDeviceMemoryProperties mem;
	qvkGetPhysicalDeviceMemoryProperties( vk.physical_device, &mem );
	VkDeviceSize local = 0, any = 0;
	for ( uint32_t i = 0; i < mem.memoryHeapCount; i++ ) {
		any = MAX( any, mem.memoryHeaps[i].size );
		if ( mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT )
			local = MAX( local, mem.memoryHeaps[i].size );
	}
	const VkDeviceSize memory = local >= 1024ull * 1024 * 1024 ? local : any;
	const VkDeviceSize budget = memory / 5;

	// shadows: the biggest sun map and near-light tiles whose atlas (two sun cascades
	// side by side, the 24 lamp tiles under them, 4 bytes a pixel) fits half the budget
	static const uint32_t pairs[][2] = { { 8192, 2048 }, { 8192, 1024 }, { 4096, 2048 }, { 4096, 1024 } };
	VkDeviceSize shadowBytes = 0;
	fullSunShadow = fullLampShadow = 0;
	for ( size_t i = 0; i < ARRAY_LEN( pairs ); i++ ) {
		const uint32_t w = pairs[i][0] * 2;
		const uint32_t perRow = w / pairs[i][1];
		const uint32_t rows = ( DEVO_LAMP_SHADOW_MAX * 6 + perRow - 1 ) / perRow;
		const uint32_t h = pairs[i][0] + rows * pairs[i][1];
		const VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
		if ( w <= maxImageSide && h <= maxImageSide && bytes <= budget / 2 ) {
			fullSunShadow = pairs[i][0];
			fullLampShadow = pairs[i][1];
			shadowBytes = bytes;
			break;
		}
	}

	// anti-aliasing: colour (half float RGBA, 8 bytes) and depth-stencil (4 bytes) for
	// every sample, halved until it fits what the shadows left
	const VkDeviceSize perSample = (VkDeviceSize)width * height * 12;
	while ( *samples > VK_SAMPLE_COUNT_2_BIT && perSample * *samples > budget - shadowBytes )
		*samples >>= 1;

	ri.Printf( PRINT_ALL, "fullrender: %u x %u, %ux anti-aliasing, sun shadow map %u, near-light shadows %u (budget %u MB)\n",
		width, height, (unsigned)*samples, fullSunShadow, fullLampShadow, (unsigned)( budget >> 20 ) );
}

qboolean R_DevoFullRender_ShadowSizes( uint32_t *sun, uint32_t *tile )
{
	*sun = fullSunShadow;
	*tile = fullLampShadow;
	return fullSunShadow ? qtrue : qfalse;
}

// true while the renderer runs for a picture: everything asks this to use its highest values
qboolean R_DevoFullRender_Active( void )
{
	return fullRender.active;
}

// RE_RenderScene: this frame draws the map
void R_DevoFullRender_WorldScene( void )
{
	fullRender.worldThisFrame = qtrue;
}

/*
=============
R_DevoFullRender_EndFrame

Called at the start of every RE_EndFrame. Counts the frames that drew the map; once
enough have been drawn, asks for the picture at the end of this frame, and on the
frame after it, restores the player's view.
=============
*/
void R_DevoFullRender_EndFrame( void )
{
	if ( !fullRender.active ) {
		return;
	}
	if ( fullRender.restoreNow ) {
		ri.Printf( PRINT_WARNING, "fullrender: the picture was interrupted, back to your own settings\n" );
		R_DevoFullRender_Finish();
		return;
	}
	if ( fullRender.done ) {
		if ( fullRender.spot + 1 < fullRender.numSpots ) {
			// (the names are printed after the last picture: printed now, they would show
			// in the console's lines along the top of the next picture)
			Q_strncpyz( fullRender.written[fullRender.spot], fullRender.name, sizeof( fullRender.written[0] ) );
			// on to the next place, still in the picture's settings (no restart between)
			fullRender.spot++;
			fullRender.moved = qfalse;
			fullRender.done = fullRender.shotQueued = qfalse;
			fullRender.worldFrames = 0;
			fullRender.startMs = ri.Milliseconds();
			return;
		}
		for ( int i = 0; i < fullRender.spot; i++ )
			ri.Printf( PRINT_ALL, "fullrender: wrote %s\n", fullRender.written[i] );
		ri.Printf( PRINT_ALL, "fullrender: wrote %s (%i x %i)\n", fullRender.name, gls.captureWidth, gls.captureHeight );
		R_DevoFullRender_Finish();
		return;
	}
	if ( fullRender.shotQueued ) {
		// (the picture was written at the end of the last frame)
		fullRender.done = qtrue;
		return;
	}

	const int now = ri.Milliseconds();
	if ( now - fullRender.startMs > FULLRENDER_GIVE_UP_MS ) {
		ri.Printf( PRINT_WARNING, "fullrender: no view of the map to take a picture of, given up\n" );
		R_DevoFullRender_Finish();
		return;
	}

	if ( fullRender.worldThisFrame ) {
		fullRender.worldFrames++;
	}
	fullRender.worldThisFrame = qfalse;

	// "fullrender spots": once the map is in view, send the camera to the next place (the
	// game's setviewpos, which goes to the server) and count the frames from there
	if ( fullRender.numSpots && !fullRender.moved && fullRender.worldFrames > 0 ) {
		const float *spot = fullRender.spots[fullRender.spot];
		ri.Cmd_ExecuteString( va( "setviewpos %g %g %g %g\n", spot[0], spot[1], spot[2], spot[3] ) );
		fullRender.moved = qtrue;
		fullRender.worldFrames = 0;
		fullRender.startMs = now;
		return;
	}

	// (the console's load messages only after the restart, before the first picture)
	const int settle = ( fullRender.numSpots ? FULLRENDER_SPOT_SETTLE_MS : FULLRENDER_SETTLE_MS )
		+ ( fullRender.spot == 0 ? (int)( ri.Cvar_VariableValue( "con_notifytime" ) * 1000.0f ) : 0 );
	const int frames = fullRender.numSpots ? FULLRENDER_SPOT_FRAMES : FULLRENDER_WARMUP_FRAMES;
	if ( fullRender.worldFrames < frames || now - fullRender.startMs < settle ) {
		return;
	}

	// the picture, written like a normal screenshot at the end of this frame (see
	// RB_SwapBuffers), at the size the frame was drawn
	time_t rawtime;
	char timeStr[32] = { 0 };
	time( &rawtime );
	strftime( timeStr, sizeof( timeStr ), "%Y-%m-%d_%H-%M-%S", localtime( &rawtime ) );
	if ( fullRender.numSpots )
		Com_sprintf( fullRender.name, sizeof( fullRender.name ), "screenshots/render_%s_spot%i.jpg", timeStr, fullRender.spot + 1 );
	else
		Com_sprintf( fullRender.name, sizeof( fullRender.name ), "screenshots/render_%s.jpg", timeStr );

	backEnd.screenshotMask |= SCREENSHOT_JPG;
	backEnd.screenShotJPGsilent = qtrue;
	Q_strncpyz( backEnd.screenshotJPG, fullRender.name, sizeof( backEnd.screenshotJPG ) );
	fullRender.shotQueued = qtrue;
}
