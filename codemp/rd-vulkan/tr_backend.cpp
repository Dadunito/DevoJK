/*
===========================================================================
Copyright (C) 1999 - 2005, Id Software, Inc.
Copyright (C) 2000 - 2013, Raven Software, Inc.
Copyright (C) 2001 - 2013, Activision, Inc.
Copyright (C) 2013 - 2015, OpenJK contributors

This file is part of the OpenJK source code.

OpenJK is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License version 2 as
published by the Free Software Foundation.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, see <http://www.gnu.org/licenses/>.
===========================================================================
*/

#include "tr_local.h"
#include "tr_allocator.h"
#include "tr_WorldEffects.h"
#include <algorithm>

backEndData_t	*backEndData;
backEndState_t	backEnd;

//bool tr_stencilled = false;
//extern qboolean tr_distortionPrePost;
//extern qboolean tr_distortionNegate; 
//extern void RB_CaptureScreenImage(void);
//extern void RB_DistortionFill(void);

#define	MAC_EVENT_PUMP_MSEC		5

#if 0
//used by RF_DISTORTION
static inline bool R_WorldCoordToScreenCoordFloat( vec3_t worldCoord, float *x, float *y )
{
	int	xcenter, ycenter;
	vec3_t	local, transformed;
	vec3_t	vfwd;
	vec3_t	vright;
	vec3_t	vup;
	float xzi;
	float yzi;

	xcenter = glConfig.vidWidth / 2;
	ycenter = glConfig.vidHeight / 2;

	//AngleVectors (tr.refdef.viewangles, vfwd, vright, vup);
	VectorCopy(tr.refdef.viewaxis[0], vfwd);
	VectorCopy(tr.refdef.viewaxis[1], vright);
	VectorCopy(tr.refdef.viewaxis[2], vup);

	VectorSubtract (worldCoord, tr.refdef.vieworg, local);

	transformed[0] = DotProduct(local,vright);
	transformed[1] = DotProduct(local,vup);
	transformed[2] = DotProduct(local,vfwd);

	// Make sure Z is not negative.
	if(transformed[2] < 0.01)
	{
		return false;
	}

	xzi = xcenter / transformed[2] * (90.0/tr.refdef.fov_x);
	yzi = ycenter / transformed[2] * (90.0/tr.refdef.fov_y);

	*x = xcenter + xzi * transformed[0];
	*y = ycenter - yzi * transformed[1];

	return true;
}

//used by RF_DISTORTION
static inline bool R_WorldCoordToScreenCoord( vec3_t worldCoord, int *x, int *y )
{
	float	xF, yF;
	bool retVal = R_WorldCoordToScreenCoordFloat( worldCoord, &xF, &yF );
	*x = (int)xF;
	*y = (int)yF;
	return retVal;
}

//number of possible surfs we can postrender.
//note that postrenders lack much of the optimization that the standard sort-render crap does,
//so it's slower.
#define MAX_POST_RENDERS	128

typedef struct postRender_s {
	int			fogNum;
	int			entNum;
	int			dlighted;
	int			depthRange;
	drawSurf_t	*drawSurf;
	shader_t	*shader;
	qboolean	eValid;
} postRender_t;

static postRender_t g_postRenders[MAX_POST_RENDERS];
static int g_numPostRenders = 0;
#endif

/*
================
RB_Hyperspace

A player has predicted a teleport, but hasn't arrived yet
================
*/
static void RB_Hyperspace(void) {
	color4ub_t c;

	if ( !backEnd.isHyperspace ) {
		// do initialization shit
	}

	if ( tess.shader != tr.whiteShader ) {
		RB_EndSurface();
		vk_set_2d();
		RB_BeginSurface( tr.whiteShader, 0, 0 );
	}

#ifdef USE_VBO
	VBO_UnBind();
#endif

	vk_set_2d();

	c[0] = c[1] = c[2] = ( backEnd.refdef.time & 255 );
	c[3] = 255;

	RB_AddQuadStamp2( backEnd.refdef.x, backEnd.refdef.y, backEnd.refdef.width, backEnd.refdef.height,
		0.0, 0.0, 0.0, 0.0, c );

	RB_EndSurface();

	tess.numIndexes = 0;
	tess.numVertexes = 0;

	backEnd.isHyperspace = qtrue;
}

#ifdef USE_PMLIGHT
static void RB_LightingPass(void);
#endif

/*
=================
RB_BeginDrawingView

Any mirrored or portaled views have already been drawn, so prepare
to actually render the visible surfaces for this view
=================
*/
static void RB_BeginDrawingView( void ) {

	// sync with gl if needed
	if ( r_finish->integer == 1 && !glState.finishCalled ) {
		vk_queue_wait_idle();

		glState.finishCalled = qtrue;
	} else if ( r_finish->integer == 0 ) {
		glState.finishCalled = qtrue;
	}

	// we will need to change the projection matrix before drawing
	// 2D images again
	backEnd.projection2D = qfalse;

	// force depth range and viewport/scissor updates
	vk.cmd->depth_range = DEPTH_RANGE_COUNT;

	// ensures that depth writes are enabled for the depth clear
	//vk_clear_depthstencil_attachments(r_shadows->integer == 2 ? qtrue : qfalse);
	vk_clear_depthstencil_attachments(qtrue);

	if ( backEnd.refdef.rdflags & RDF_HYPERSPACE ) {
		RB_Hyperspace();

		backEnd.projection2D = qfalse;

		// force depth range and viewport/scissor updates
		vk.cmd->depth_range = DEPTH_RANGE_COUNT;
	} else {
		backEnd.isHyperspace = qfalse;
	}

	glState.faceCulling = -1;		// force face culling to set next time

	// we will only draw a sun if there was sky rendered in this view
	backEnd.skyRenderedThisView = qfalse;
}

static void RB_PrepareForEntity( int entityNum, float originalTime )
{
	Vk_Depth_Range depthRange = DEPTH_RANGE_NORMAL;

	if ( entityNum != REFENTITYNUM_WORLD )
	{
		backEnd.currentEntity = &backEnd.refdef.entities[entityNum];
		backEnd.refdef.floatTime = originalTime - backEnd.currentEntity->e.shaderTime;

		// set up the transformation matrix
		R_RotateForEntity(backEnd.currentEntity, &backEnd.viewParms, &backEnd.ori );
				
		// No depth at all, very rare but some things for seeing through walls
		if ( backEnd.currentEntity->e.renderfx & RF_NODEPTH )
			depthRange = DEPTH_RANGE_ZERO;
					
		// hack the depth range to prevent view model from poking into walls
		if (backEnd.currentEntity->e.renderfx & RF_DEPTHHACK)
			depthRange = DEPTH_RANGE_WEAPON;
	}
	else
	{
		backEnd.currentEntity = &tr.worldEntity;
		backEnd.refdef.floatTime = originalTime;

		backEnd.ori  = backEnd.viewParms.world;
	}

	// we have to reset the shaderTime as well otherwise image animations on
	// the world (like water) continue with the wrong frame
	tess.shaderTime = backEnd.refdef.floatTime - tess.shader->timeOffset;
	
	vk_set_depthrange( depthRange );
}


static void RB_SubmitDrawSurfs( drawSurf_t *drawSurfs, int numDrawSurfs, float originalTime ) 
{
	uint32_t		i; 
	drawSurf_t		*drawSurf;	
	shader_t *shader;
	int entityNum, fogNum, cubemapIndex, reType;

	shader_t	*oldShader = nullptr;
	int			oldEntityNum = -1;
	uint32_t	oldSort = MAX_UINT;
	float		oldShaderSort = -1;
	int			oldFogNum = -1;
	int			oldReType = -1;
	int			oldCubemapIndex = -1;
	CBoneCache *oldBoneCache = nullptr;

	qboolean	push_constant;

	for ( i = 0, drawSurf = drawSurfs; i < numDrawSurfs; i++, drawSurf++ )
	{
		R_DecomposeSort( drawSurf->sort, &entityNum, &shader, &cubemapIndex );
		fogNum = drawSurf->fogIndex;

		if ( vk.renderPassIndex == RENDER_PASS_SCREENMAP && entityNum != REFENTITYNUM_WORLD && backEnd.refdef.entities[entityNum].e.renderfx & RF_DEPTHHACK )
			continue;

		// check if we have any dynamic glow surfaces before dglow pass
		if( !backEnd.hasGlowSurfaces && vk.dglowActive && !backEnd.isGlowPass && shader->hasGlow )
			backEnd.hasGlowSurfaces = qtrue;

		// if we're rendering glowing objects, but this shader has no stages with glow, skip it!
		if ( backEnd.isGlowPass && !shader->hasGlow )
			continue;

		if ( *drawSurf->surface == SF_MDX )
		{
			if ( ((CRenderableSurface*)drawSurf->surface)->boneCache != oldBoneCache )
			{
				RB_EndSurface();
				RB_BeginSurface(shader, fogNum, cubemapIndex);
				oldBoneCache = ((CRenderableSurface*)drawSurf->surface)->boneCache;
				vk.cmd->bones_ubo_offset = RB_GetBoneUboOffset((CRenderableSurface*)drawSurf->surface);
			}
		}

		if (shader == oldShader &&
			fogNum == oldFogNum &&
			cubemapIndex == oldCubemapIndex &&
			entityNum == oldEntityNum && 
			backEnd.refractionFill == shader->useDistortion )
		{
			// fast path, same as previous sort
			rb_surfaceTable[*drawSurf->surface](drawSurf->surface);
			continue;
		}
		//oldSort = drawSurf->sort;

		//
		// change the tess parameters if needed
		// a "entityMergable" shader is a shader that can have surfaces from seperate
		// entities merged into a single batch, like smoke and blood puff sprites
		
		push_constant = qfalse;
		reType = (entityNum == REFENTITYNUM_WORLD) ? -1 : backEnd.refdef.entities[entityNum].e.reType;
		//if (((oldSort ^ drawSurf->sort) & ~QSORT_REFENTITYNUM_MASK) || !shader->entityMergable) {
		if (shader != oldShader ||
			fogNum != oldFogNum ||
			cubemapIndex != oldCubemapIndex 
			|| ( entityNum != oldEntityNum && ( !tess.entityMergable || reType != oldReType ) ) )
		{		
			//if ( oldShader != NULL )
				RB_EndSurface();

#ifdef USE_PMLIGHT
			//#define INSERT_POINT SS_FOG

			/*if ( backEnd.refdef.numLitSurfs && oldShaderSort < INSERT_POINT && shader->sort >= INSERT_POINT ) {
				RB_LightingPass();

				oldEntityNum = -1; // force matrix setup
			}*/
			oldShaderSort = shader->sort;
#endif

			RB_BeginSurface( shader, fogNum, cubemapIndex );
			oldShader = shader;
			oldFogNum = fogNum;
			oldReType = reType;
			oldCubemapIndex = cubemapIndex;

			push_constant = qtrue;
		}

		//oldSort = drawSurf->sort;

		//
		// change the modelview matrix if needed
		//
		if ( entityNum != oldEntityNum )
		{
			RB_PrepareForEntity( entityNum, originalTime );

			if ( push_constant ) {
				Com_Memcpy(vk_world.modelview_transform, backEnd.ori.modelViewMatrix, 64);
				vk_update_mvp(NULL);
			}

			oldEntityNum = entityNum;
		}

		qboolean isDistortionShader = (qboolean)
			((shader->useDistortion == qtrue) || (backEnd.currentEntity && backEnd.currentEntity->e.renderfx & RF_DISTORTION));

		if ( backEnd.refractionFill != isDistortionShader ) {
			if ( vk.refractionActive && vk.renderPassIndex != RENDER_PASS_REFRACTION && !backEnd.hasRefractionSurfaces )
				backEnd.hasRefractionSurfaces = qtrue;

			// skip refracted surfaces in main pass, 
			// and non-refracted surfaces in refraction pass 
			continue;	
		}

		// add the triangles for this surface
		rb_surfaceTable[*drawSurf->surface]( drawSurf->surface );
	}

	// draw the contents of the last shader batch
	if ( oldShader != NULL )
		RB_EndSurface();
}

static void vk_update_camera_constants( const trRefdef_t *refdef, const viewParms_t *viewParms ) 
{
	// set
	vkUniformCamera_t uniform = {};

	Com_Memcpy( uniform.viewOrigin, refdef->vieworg, sizeof( vec3_t) );
	uniform.viewOrigin[3] = refdef->floatTime;

	// DevoJK: screen-space reflections were made from the last frame (vk_ssr_capture):
	// only in the player's own view of the same map - not while the cubemaps are taken, in
	// a portal, a sky portal or a view without the map
	if ( vk.ssrActive && vk.ssr.valid && vk.ssr.world == tr.world && tr.world
		&& viewParms->targetCube == NULL && viewParms->portalView == PV_NONE
		&& !( refdef->rdflags & ( RDF_NOWORLDMODEL | RDF_SKYBOXPORTAL ) ) ) {
		Com_Memcpy( uniform.ssrPrevClip, vk.ssr.clip, sizeof( vk.ssr.clip ) );
		uniform.ssrParams[0] = 1.0f;
		uniform.ssrParams[1] = 1.0f;	// (their strength)
	}

	/*
	const float* p = viewParms->projectionMatrix;
	float proj[16];
	Com_Memcpy(proj, p, 64);

	proj[5] = -p[5];
	//myGlMultMatrix(vk_world.modelview_transform, proj, uniform.mvp);
	myGlMultMatrix(viewParms->world.modelViewMatrix, proj, uniform.mvp);
	*/

	vk.cmd->camera_ubo_offset = vk_append_uniform( &uniform, sizeof(uniform), vk.uniform_camera_item_size );
}

#ifdef VK_DLIGHT_GPU
/*
Tiled light culling: which of the view's tiles (DEVO_TILE_COLS x DEVO_TILE_ROWS) each
light can reach. A light lights nothing beyond its radius, so its sphere is projected
onto the screen - conservatively: the bounds only ever grow - and the tiles under it get
its bit, one tile of margin around. A light behind the camera reaches no tile; one around
the camera, or right in front of it, reaches all of them. Views where the projection to
render pixels is less certain (mirrors, portals, cubemap captures) keep every light
everywhere. The shader then looks only at its own tile's lights (see pbr.glsl).
*/
static void R_DevoGI_TileLights( const viewParms_t *vp, vkUniformLight_t &u )
{
	// (every view: the shader filters by it whether the view has tiles or not)
	// each light's mask channel (see devo_chan_mask), from its packed origin.w
	Com_Memset( u.devo_chan_mask, 0, sizeof( u.devo_chan_mask ) );
	for ( uint32_t i = 0; i < u.num_lights && i < 128; i++ ) {
		const float w = u.light[i].origin[3];
		const uint32_t word = i >> 5, bit = 1u << ( i & 31 );
		const float type = fmodf( w, 10.0f );
		const int channel = (int)floorf( fmodf( w, 1000.0f ) / 10.0f ) - 1;
		const int slot = (int)floorf( w / 1000.0f ) - 1;
		const bool nearLamp = slot >= 0 && slot < (int)u.devo_lamp_shadow_params[0];
		if ( type <= 0.5f )
			u.devo_chan_mask[DEVO_MASK_CHANNELS][word] |= bit;			// the game's own lights
		else if ( channel >= 0 && channel < DEVO_MASK_CHANNELS )
			u.devo_chan_mask[channel][word] |= bit;
		else if ( type > 3.5f || nearLamp )
			u.devo_chan_mask[DEVO_MASK_CHANNELS][word] |= bit;			// coloured, or throwing shadows
	}
	Vector4Set( u.devo_tile_rect, 0.0f, 0.0f, 0.0f, 0.0f );
	if ( !vp || vp->portalView != PV_NONE || vp->targetCube || vp->devoShadow || u.num_lights == 0 )
		return;
	const float tanX = tanf( DEG2RAD( vp->fovX ) * 0.5f ), tanY = tanf( DEG2RAD( vp->fovY ) * 0.5f );
	if ( tanX <= 0.0f || tanY <= 0.0f )
		return;
	// the view in render pixels, as the renderer sets its viewport (see get_viewport_rect)
	const float rx = vp->viewportX * vk.renderScaleX;
	const float ry = (float)vk.renderHeight - ( vp->viewportY + vp->viewportHeight ) * vk.renderScaleY;
	const float rw = vp->viewportWidth * vk.renderScaleX, rh = vp->viewportHeight * vk.renderScaleY;
	if ( rw < 1.0f || rh < 1.0f )
		return;
	const int cols = DEVO_TILE_COLS, rows = DEVO_TILE_ROWS;
	Com_Memset( u.devo_tile_mask, 0, sizeof( u.devo_tile_mask ) );
	Com_Memset( u.devo_slice_mask, 0, sizeof( u.devo_slice_mask ) );
	VectorCopy( vp->ori.axis[0], u.devo_view_fwd );
	u.devo_view_fwd[3] = DotProduct( vp->ori.origin, vp->ori.axis[0] );
	// the slice a distance from the camera falls in (as the shader works it out)
	auto sliceOf = []( float zv ) {
		const float s = floorf( log2f( Q_max( zv, DEVO_SLICE_NEAR ) / DEVO_SLICE_NEAR ) * DEVO_SLICES_PER_OCTAVE );
		return Com_Clampi( 0, DEVO_SLICES - 1, (int)s );
	};
	// r_devoGI_tileStats 1: how many lights the tiles carry, printed once
	static cvar_t *tileStats = ri.Cvar_Get( "r_devoGI_tileStats", "0", CVAR_TEMP, "DevoGI: print once how many lights the screen tiles carry (with each lamp's full reach, and as far as its light can still show)" );
	const bool stats = tileStats->integer != 0;
	double sumFull = 0, sumUsed = 0;
	for ( uint32_t i = 0; i < u.num_lights && i < 128; i++ ) {
		const vkUniformLightEntry_t &e = u.light[i];
		vec3_t d;
		VectorSubtract( e.origin, vp->ori.origin, d );
		const float z = DotProduct( d, vp->ori.axis[0] );
		const float x = -DotProduct( d, vp->ori.axis[1] );	// (axis 1 points left)
		const float y = DotProduct( d, vp->ori.axis[2] );
		const float rFull = e.radius > 0.0f ? e.radius : 1.0f;
		/*
		A DevoGI lamp only reaches as far as its light can still show. The shader leaves a
		lamp out wherever the light arriving is below 0.0005 (it fades out from 0.001, a
		quarter of the smallest step of a lightmap): its 1 / distance^2 falls below that at
		sqrt( strength / 0.0005 ),
		often long before the lamp's full reach. Beyond it the lamp only cost the pixels a
		look at it and added nothing, so the tiles there don't list it: the picture is
		exactly the same. (A glowing rectangle, up close, is lit by its exact shape: its
		near zone is kept whole.)
		*/
		float r = rFull;
		if ( fmodf( e.origin[3], 10.0f ) > 0.5f ) {
			const float power = Q_max( e.color[0], Q_max( e.color[1], e.color[2] ) );
			float cut = sqrtf( Q_max( power, 0.0f ) / 0.0005f );	// (the shader fades it out down to 0.0005)
			if ( e.axis[3] > 0.0f ) {
				const float ext = 4.0f * Q_max( VectorLength( e.axis ), e.axis[3] );
				cut = Q_max( cut, ext );
			}
			r = Q_max( 1.0f, Q_min( rFull, cut ) );
		}
		int c0 = 0, c1 = cols - 1, r0 = 0, r1 = rows - 1;
		if ( stats ) {
			// (the same bounds with the full reach, only to count them)
			int a0 = 0, a1 = cols - 1, b0 = 0, b1 = rows - 1;
			bool on = z + rFull > 0.0f;
			if ( on && z - rFull > 4.0f ) {
				const float zn = z - rFull, zf = z + rFull;
				const float xmin = ( x - rFull ) / ( x - rFull < 0.0f ? zn : zf ), xmax = ( x + rFull ) / ( x + rFull > 0.0f ? zn : zf );
				const float ymin = ( y - rFull ) / ( y - rFull < 0.0f ? zn : zf ), ymax = ( y + rFull ) / ( y + rFull > 0.0f ? zn : zf );
				const float u0 = 0.5f + 0.5f * xmin / tanX, u1 = 0.5f + 0.5f * xmax / tanX;
				const float v0 = 0.5f - 0.5f * ymax / tanY, v1 = 0.5f - 0.5f * ymin / tanY;
				on = !( u1 < 0.0f || u0 > 1.0f || v1 < 0.0f || v0 > 1.0f );
				a0 = Com_Clampi( 0, cols - 1, (int)floorf( u0 * cols ) - 1 );
				a1 = Com_Clampi( 0, cols - 1, (int)floorf( u1 * cols ) + 1 );
				b0 = Com_Clampi( 0, rows - 1, (int)floorf( v0 * rows ) - 1 );
				b1 = Com_Clampi( 0, rows - 1, (int)floorf( v1 * rows ) + 1 );
			}
			if ( on )
				sumFull += (double)( a1 - a0 + 1 ) * ( b1 - b0 + 1 );
		}
		if ( z + r <= 0.0f )
			continue;	// entirely behind the camera
		if ( z - r > 4.0f ) {
			const float zn = z - r, zf = z + r;
			// the sphere's screen bounds, in tan space: never too small
			const float xmin = ( x - r ) / ( x - r < 0.0f ? zn : zf ), xmax = ( x + r ) / ( x + r > 0.0f ? zn : zf );
			const float ymin = ( y - r ) / ( y - r < 0.0f ? zn : zf ), ymax = ( y + r ) / ( y + r > 0.0f ? zn : zf );
			// to 0..1 across the view (v down)
			const float u0 = 0.5f + 0.5f * xmin / tanX, u1 = 0.5f + 0.5f * xmax / tanX;
			const float v0 = 0.5f - 0.5f * ymax / tanY, v1 = 0.5f - 0.5f * ymin / tanY;
			if ( u1 < 0.0f || u0 > 1.0f || v1 < 0.0f || v0 > 1.0f )
				continue;	// off the screen
			c0 = Com_Clampi( 0, cols - 1, (int)floorf( u0 * cols ) - 1 );
			c1 = Com_Clampi( 0, cols - 1, (int)floorf( u1 * cols ) + 1 );
			r0 = Com_Clampi( 0, rows - 1, (int)floorf( v0 * rows ) - 1 );
			r1 = Com_Clampi( 0, rows - 1, (int)floorf( v1 * rows ) + 1 );
		}
		const uint32_t word = i >> 5, bit = 1u << ( i & 31 );
		for ( int ty = r0; ty <= r1; ty++ )
			for ( int tx = c0; tx <= c1; tx++ )
				u.devo_tile_mask[ty * cols + tx][word] |= bit;
		sumUsed += (double)( c1 - c0 + 1 ) * ( r1 - r0 + 1 );
		// the distance slices its sphere spans (one slice of margin either side)
		const int s0 = Q_max( 0, sliceOf( z - r ) - 1 ), s1 = Q_min( DEVO_SLICES - 1, sliceOf( z + r ) + 1 );
		for ( int s = s0; s <= s1; s++ )
			u.devo_slice_mask[s][word] |= bit;
	}
	if ( stats ) {
		int most = 0;
		for ( int t = 0; t < cols * rows; t++ ) {
			int n = 0;
			for ( int w = 0; w < 4; w++ )
				for ( uint32_t b = u.devo_tile_mask[t][w]; b; b &= b - 1 )
					n++;
			most = Q_max( most, n );
		}
		// and with the distance slices: per tile and slice, as a pixel there sees it
		double sumSliced = 0;
		int mostSliced = 0;
		for ( int t = 0; t < cols * rows; t++ )
			for ( int s = 0; s < DEVO_SLICES; s++ ) {
				int n = 0;
				for ( int w = 0; w < 4; w++ )
					for ( uint32_t b = u.devo_tile_mask[t][w] & u.devo_slice_mask[s][w]; b; b &= b - 1 )
						n++;
				sumSliced += n;
				mostSliced = Q_max( mostSliced, n );
			}
		ri.Printf( PRINT_ALL, "DevoGI tiles: %u lights in the list; per tile on average %.1f with their full reach, %.1f as far as their light shows (most in one tile: %d); with the distance slices %.1f (most: %d)\n",
			u.num_lights, sumFull / ( cols * rows ), sumUsed / ( cols * rows ), most, sumSliced / ( cols * rows * DEVO_SLICES ), mostSliced );
		ri.Cvar_Set( "r_devoGI_tileStats", "0" );
	}
	Vector4Set( u.devo_tile_rect, rx, ry, rw, rh );
}
#endif

static void vk_update_light_constants( const trRefdef_t *refdef, const viewParms_t *viewParms ) {
	vkUniformLight_t uniform = {};

#ifdef VK_DLIGHT_GPU
	uint32_t i;
	size_t size;

	size = offsetof( vkUniformLight_t, light );	// the header: counts and the DevoGI sun

	if ( vk.useGPUDLight )
	{
		uniform.num_lights = refdef->num_dlights;

		for ( i = 0; i < refdef->num_dlights; i++ )
		{
			const dlight_t* light = refdef->dlights + i;

			VectorCopy(light->origin, uniform.light[i].origin);
			VectorScale(light->color, light->radius / 25.f, uniform.light[i].color);
			uniform.light[i].radius = light->radius;
			Vector4Set( uniform.light[i].axis, 0.0f, 0.0f, 0.0f, 0.0f );	// (a point)
		}

		// DevoGI live lighting: the map's lamps and the sun join the list
		R_DevoGI_FillLights( refdef, &uniform );
		i = uniform.num_lights;
		// and each tile of the view gets the list of the lights that can reach it
		R_DevoGI_TileLights( viewParms, uniform );

		size = offsetof( vkUniformLight_t, light ) + ( i * sizeof(vkUniformLightEntry_t) );
		// the tile masks lie after the whole light list: uploaded only when this view uses
		// them (the main view). Every view - the sun's, the near lights' shadow views - sent
		// the whole table before, half a megabyte a frame, and the frames crawled.
		if ( uniform.devo_tile_rect[2] > 0.0f )
			size = sizeof( vkUniformLight_t );
	} 
	else 
	{
		uniform.num_lights = 0;
	}

	vk.cmd->light_ubo_offset = vk_append_uniform( &uniform, size, vk.uniform_light_item_size );
#else	
	uniform.item[0] = 0.0f;
	uniform.item[1] = 1.0f;
	uniform.item[2] = 2.0f;
	uniform.item[3] = 3.0f;

	vk.cmd->light_ubo_offset = vk_append_uniform( &uniform, sizeof(uniform), vk.uniform_light_item_size );
#endif
}

static void vk_update_entity_light_constants( vkUniformEntity_t &uniform, const trRefEntity_t *refEntity ) 
{
	static const float normalizeFactor = 1.0f / 255.0f;

	VectorScale(refEntity->ambientLight, normalizeFactor, uniform.ambientLight);
	// DevoGI live lighting: the model's view of the sun (its baked shadow), from the probes
	uniform.ambientLight[3] = R_DevoGI_LiveActive() ? refEntity->devoSunVis : 1.0f;
	VectorScale(refEntity->directedLight, normalizeFactor, uniform.directedLight);
	VectorCopy(refEntity->lightDir, uniform.localLightOrigin);

	uniform.localLightOrigin[3] = 0.0f;
}

static void vk_update_entity_matrix_constants( vkUniformEntity_t &uniform, const trRefEntity_t *refEntity ) 
{
	orientationr_t ori;

	// backend ref cant be right
	/*if ( refEntity == &tr.worldEntity ) {
		ori = backEnd.viewParms.world;
		Matrix16Identity( uniform.modelMatrix );
	}else{
		R_RotateForEntity( refEntity, &backEnd.viewParms, &ori );
		Matrix16Copy( ori.modelMatrix, uniform.modelMatrix );
	}*/

	R_RotateForEntity(refEntity, &backEnd.viewParms, &ori);
	Matrix16Copy(ori.modelMatrix, uniform.modelMatrix);
	VectorCopy(ori.viewOrigin, uniform.localViewOrigin);

	Com_Memcpy( &uniform.localViewOrigin, ori.viewOrigin, sizeof( vec3_t) );
	uniform.localViewOrigin[3] = 0.0f;
}

static void vk_update_entity_constants( const trRefdef_t *refdef ) {
	uint32_t i;
	Com_Memset( vk.cmd->entity_ubo_offset, 0, sizeof(vk.cmd->entity_ubo_offset) );

	for ( i = 0; i < refdef->num_entities; i++ ) {
		trRefEntity_t *ent = &refdef->entities[i];

		R_SetupEntityLighting( refdef, ent );

		vkUniformEntity_t uniform = {};
		vk_update_entity_light_constants( uniform, ent );
		vk_update_entity_matrix_constants( uniform, ent );

		vk.cmd->entity_ubo_offset[i] = vk_append_uniform( &uniform, sizeof(uniform), vk.uniform_entity_item_size );
	}

	const trRefEntity_t *ent = &tr.worldEntity;
	vkUniformEntity_t uniform = {};
	vk_update_entity_light_constants( uniform, ent );
	vk_update_entity_matrix_constants( uniform, ent );

	vk.cmd->entity_ubo_offset[REFENTITYNUM_WORLD] = vk_append_uniform( &uniform, sizeof(uniform), vk.uniform_entity_item_size );
}

static void vk_update_ghoul2_constants( const trRefdef_t *refdef ) {
	uint32_t i;

	for ( i = 0; i < refdef->num_entities; i++ )
	{
		const trRefEntity_t *ent = &refdef->entities[i];
		if (ent->e.reType != RT_MODEL)
			continue;

		model_t *model = R_GetModelByHandle(ent->e.hModel);
		if (!model)
			continue;

		switch (model->type)
		{
		case MOD_MDXM:
		case MOD_BAD:
		{
			// Transform Bones and upload them
			RB_TransformBones( ent, refdef );
		}
		break;

		default:
			break;
		}
	}
}

static void vk_update_fog_constants(const trRefdef_t* refdef)
{
	uint32_t i;
	size_t size;
	vkUniformFog_t uniform = {};

	uniform.num_fogs = tr.world ? ( tr.world->numfogs - 1 ) : 0;

	size = sizeof(vec4_t);

	for ( i = 0; i < MIN(uniform.num_fogs, 16); ++i )
	{
		const fog_t *fog = tr.world->fogs + i + 1;
		vkUniformFogEntry_t *fogData = uniform.fogs + i;

		VectorCopy4( fog->surface, fogData->plane );
		VectorCopy4( fog->color, fogData->color );
		fogData->depthToOpaque = sqrtf(-logf(1.0f / 255.0f)) / fog->parms.depthForOpaque;
		fogData->hasPlane = fog->hasSurface;
	}

	size += (i * sizeof(vkUniformFogEntry_t));

	vk.cmd->fogs_ubo_offset = vk_append_uniform( &uniform, size, vk.uniform_fogs_item_size );
}

static void RB_UpdateUniformConstants( const trRefdef_t *refdef, const viewParms_t *viewParms ) 
{
	vk_update_camera_constants( refdef, viewParms );
	vk_update_light_constants( refdef, viewParms );
	vk_update_entity_constants( refdef );
	vk_update_ghoul2_constants( refdef );
	vk_update_fog_constants( refdef );
}

void RB_BindDescriptorSets( const DrawItem& drawItem ) 
{
	uint32_t offsets[VK_DESC_UNIFORM_COUNT + 1], offset_count;
	uint32_t start, end, count;

	start = drawItem.descriptor_set.start;
	if (start == ~0U)
		return;

	end = drawItem.descriptor_set.end;

	offset_count = 0;
	if (start == VK_DESC_UNIFORM) { // uniform offset or storage offset
		offsets[offset_count++] = drawItem.descriptor_set.offset[start];
		offsets[offset_count++] = drawItem.descriptor_set.offset[VK_DESC_UNIFORM_CAMERA_BINDING];
		offsets[offset_count++] = drawItem.descriptor_set.offset[VK_DESC_UNIFORM_LIGHT_BINDING];
		offsets[offset_count++] = drawItem.descriptor_set.offset[VK_DESC_UNIFORM_ENTITY_BINDING];
		offsets[offset_count++] = drawItem.descriptor_set.offset[VK_DESC_UNIFORM_BONES_BINDING];
		offsets[offset_count++] = drawItem.descriptor_set.offset[VK_DESC_UNIFORM_FOGS_BINDING];
		offsets[offset_count++] = drawItem.descriptor_set.offset[VK_DESC_UNIFORM_GLOBAL_BINDING];
		
		// ~sunny, bit of a hack
		if ( drawItem.pipeline_layout == vk.pipeline_layout_surface_sprite )
		{
			offsets[offset_count] = drawItem.descriptor_set.offset[offset_count];
			offset_count++;
		}
	}

	count = end - start + 1;

	qvkCmdBindDescriptorSets(vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
		drawItem.pipeline_layout, start, count, drawItem.descriptor_set.current + start, offset_count, offsets);
}

static Pass *RB_CreatePass( Allocator& allocator, int capacity )
{
	Pass *pass = ojkAlloc<Pass>( *backEndData->perFrameMemory );
	*pass = {};
	pass->maxDrawItems = capacity;
	pass->drawItems = ojkAllocArray<DrawItem>( allocator, pass->maxDrawItems );
	return pass;
}

/*
DevoJK depth pre-pass. The map is drawn in material order, not front to back, so where a
wall stands in front of a floor, a pillar and the next room, every one of them was lit at
that pixel - the light list, the sun's shadows, the highlights, the reflections - and all
but the front one thrown away. So first the map's solid surfaces are drawn once into the
depth buffer only (their own vertex program, no colour, no lighting), and when they are
then drawn lit, a pixel behind the front surface fails the depth test before its lighting
runs: each pixel is lit once. The picture is the same: the lit pass still decides every
pixel as before (the pre-pass depth lies a hair further away, so the front surface always
passes). Only the map's own solid, opaque surfaces take part; glass, alpha-tested leaves
and grates, decals, the sky, models and the first-person weapon are drawn as before.
*/
/*
The same depth-only programs draw the shadow maps (the sun's two views and the views of
the lamps throwing the shadows of what moves): a shadow map keeps only depth, but every
surface was drawn into it with its full lit program - the light list, the sun, the
reflections - for every texel, and the colour thrown away. Solid surfaces now write their
depth and nothing else; alpha-tested ones (grates, leaves) keep their program, which cuts
their holes. The shadows are the same.
*/
static uint32_t devoDepthPipe[2][MAX_VK_PIPELINES];	// a pipeline's depth-only twins (pre-pass, shadow map)

static qboolean RB_DevoPrepassItem( const DrawItem &item, qboolean worldOnly = qtrue )
{
	if ( worldOnly && ( !item.vbo_world_index || item.ibo != nullptr || item.indexedIndirect ) )
		return qfalse;		// the map's own surfaces only
	if ( item.depthRange != DEPTH_RANGE_NORMAL || item.polygonOffset || item.pipeline >= vk.pipelines_count )
		return qfalse;
	const Vk_Pipeline_Def &d = vk.pipelines[item.pipeline].def;
	if ( d.devo_depth_only || d.shader_type < TYPE_GENERIC_BEGIN || d.surface_sprite_flags || d.allow_discard
		|| d.shadow_phase != SHADOW_DISABLED || d.polygon_offset || d.primitives == LINE_LIST || d.primitives == POINT_LIST )
		return qfalse;
	const uint32_t sb = d.state_bits;
	if ( !( sb & GLS_DEPTHMASK_TRUE ) )
		return qfalse;
	if ( sb & ( GLS_SRCBLEND_BITS | GLS_DSTBLEND_BITS | GLS_ATEST_BITS | GLS_DEPTHTEST_DISABLE | GLS_DEPTHFUNC_EQUAL | GLS_POLYMODE_LINE ) )
		return qfalse;
	return qtrue;
}

// kind 1: the pre-pass (a hair further away), 2: a shadow map (exact depth)
static uint32_t RB_DevoDepthPipeline( uint32_t pipeline, int kind )
{
	Vk_Pipeline_Def def = vk.pipelines[pipeline].def;
	def.devo_depth_only = kind;
	uint32_t &cached = devoDepthPipe[kind - 1][pipeline];
	if ( cached < vk.pipelines_count && memcmp( &vk.pipelines[cached].def, &def, sizeof( def ) ) == 0 )
		return cached;
	cached = vk_find_pipeline_ext( 0, &def, qfalse );
	return cached;
}

static void RB_DrawItems( int numDrawItems, const DrawItem *drawItems, qboolean depthOnly = qfalse ) 
{
	// a shadow map: solid surfaces with the depth-only program, the rest as they are
	static cvar_t *shadowDepth = ri.Cvar_Get( "r_devoShadowDepthOnly", "1", CVAR_ARCHIVE, "DevoJK: draw solid surfaces into the shadow maps with a depth-only program (same shadows, faster)\n 0: off\n 1: on" );
	const qboolean shadowMap = ( vk.renderPassIndex == RENDER_PASS_DEVO_SHADOW && shadowDepth->integer ) ? qtrue : qfalse;

	uint32_t i;
	VkViewport viewport;
	VkRect2D scissor_rect;

	for ( i = 0; i < numDrawItems; ++i )
	{
		const DrawItem& drawItem = drawItems[i];

		// (the pre-pass binds what every item binds, drawn or not: an item only binds what
		// changed since the one before it)
		RB_BindDescriptorSets( drawItem );

		const qboolean draw = depthOnly ? RB_DevoPrepassItem( drawItem ) : qtrue;
		if ( draw ) {
			if ( depthOnly )
				vk_bind_pipeline( RB_DevoDepthPipeline( drawItem.pipeline, 1 ) );
			else if ( shadowMap && RB_DevoPrepassItem( drawItem, qfalse ) )
				vk_bind_pipeline( RB_DevoDepthPipeline( drawItem.pipeline, 2 ) );
			else
				vk_bind_pipeline( drawItem.pipeline );
		}

		if( drawItem.bind_count )
			qvkCmdBindVertexBuffers( vk.cmd->command_buffer, 
			drawItem.bind_base, drawItem.bind_count, 
			drawItem.shade_buffers, drawItem.shade_offset + drawItem.bind_base );

		if ( vk.cmd->depth_range != drawItem.depthRange ) 
		{
			vk.cmd->depth_range = drawItem.depthRange;

			get_scissor_rect(&scissor_rect);

			if (memcmp(&vk.cmd->scissor_rect, &scissor_rect, sizeof(scissor_rect)) != 0) {
				qvkCmdSetScissor(vk.cmd->command_buffer, 0, 1, &scissor_rect);
				vk.cmd->scissor_rect = scissor_rect;
			}

			get_viewport(&viewport, drawItem.depthRange);
			qvkCmdSetViewport(vk.cmd->command_buffer, 0, 1, &viewport);
		}

		if ( !draw )
			continue;

		if ( drawItem.polygonOffset && !depthOnly )
			qvkCmdSetDepthBias( vk.cmd->command_buffer, r_offsetUnits->value, 0.0f, r_offsetFactor->value );

		// push constants
		// use push constants for materials as well?
		vk_update_mvp( drawItem.mvp );
		
		// model vbo
		if ( drawItem.ibo != nullptr ) 
		{		
			if ( drawItem.indexedIndirect ) {

				// ~sunny, bit of a hack
				if ( drawItem.pipeline_layout == vk.pipeline_layout_surface_sprite )
					vk_bind_index_buffer( drawItem.ibo->buffer, 0, VK_INDEX_TYPE_UINT16 );
				else
					vk_bind_index_buffer( drawItem.ibo->buffer, 0 );

				qvkCmdDrawIndexedIndirect( 
					vk.cmd->command_buffer, 
					vk.cmd->indirect_buffer,
					drawItem.draw.params.indexedIndirect.offset,
					drawItem.draw.params.indexedIndirect.numDraws,
					sizeof(VkDrawIndexedIndirectCommand)
					);
				continue;
			}

			vk_bind_index_buffer( drawItem.ibo->buffer,  drawItem.draw.params.indexed.index_offset );
			qvkCmdDrawIndexed( vk.cmd->command_buffer, drawItem.draw.params.indexed.num_indexes, 1, 0, 0, 0 );
		}

		// world vbo
		else if ( drawItem.vbo_world_index ) 
		{
			uint32_t j;

			// can render both ibo items and soft buffer items consecutive
			if ( drawItem.draw.params.indexed.world.ibo_items_count ) {
				vk_bind_index_buffer( vk.vbo.vertex_buffer, drawItem.draw.params.indexed.world.ibo_offset );

				for ( j = 0; j < drawItem.draw.params.indexed.world.ibo_items_count; ++j )
					qvkCmdDrawIndexed( vk.cmd->command_buffer,  drawItem.draw.params.indexed.world.ibo_items[j].indexCount, 1, drawItem.draw.params.indexed.world.ibo_items[j].firstIndex, 0, 0 );
			}

			if ( drawItem.draw.params.indexed.world.soft_buffer_indexes ) {
				vk_bind_index_buffer( vk.cmd->vertex_buffer, drawItem.draw.params.indexed.world.soft_buffer_offset );
				qvkCmdDrawIndexed( vk.cmd->command_buffer, drawItem.draw.params.indexed.world.soft_buffer_indexes, 1, 0, 0, 0 );	
			}
		}

		// draw from vertex buffer
		else 
		{
			if ( drawItem.indexed ) {
				vk_bind_index_buffer( vk.cmd->vertex_buffer, drawItem.draw.params.indexed.index_offset );
				qvkCmdDrawIndexed( vk.cmd->command_buffer, drawItem.draw.params.indexed.num_indexes, 1, 0, 0, 0 ) ;
				continue;
			}

			qvkCmdDraw( vk.cmd->command_buffer, drawItem.draw.params.arrays.num_vertexes, 1, 0, 0 );
		}
	}
}

void RB_AddDrawItem( Pass *pass, const DrawItem& drawItem )
{
	// there will be no pass if we are drawing a 2D object, 
	// flare, shadow or debug item.
	if ( pass )
	{
		if ( pass->numDrawItems >= pass->maxDrawItems )
		{
			assert(!"Ran out of space for pass");
			// DevoJK: what this item would have bound is still missing on the graphics card,
			// so the next one binds it along with its own
			if ( drawItem.pipeline_layout == vk.pipeline_layout && drawItem.descriptor_set.start != ~0U ) {
				vk.cmd->descriptor_set.start = drawItem.descriptor_set.start;
				vk.cmd->descriptor_set.end = drawItem.descriptor_set.end;
			}
			return;
		}

		pass->drawItems[pass->numDrawItems++] = drawItem;
		return;
	}

	RB_DrawItems( 1, &drawItem ); // draw immidiate	
}

/*
DevoJK: binds everything a draw item uses, not only what changed since the one before it.
A pass drawn a second time (the depth pre-pass, then the lit one) starts over with the
pictures of its last item still bound, while its first items only bind what differed when
they were put in the list. With glass in view, which is drawn last, the floors then showed
the picture meant for the glass.
*/
static void RB_BindAllDescriptorSets( const DrawItem& drawItem )
{
	if ( drawItem.pipeline_layout != vk.pipeline_layout )
		return;		// (surface sprites bind all of theirs anyway)

	const int sets = ( vk.maxBoundDescriptorSets >= VK_DESC_COUNT ) ? VK_DESC_COUNT : 4;
	for ( int i = 0; i < sets; i++ ) {
		if ( drawItem.descriptor_set.current[i] == VK_NULL_HANDLE )
			continue;
		DrawItem one = drawItem;
		one.descriptor_set.start = one.descriptor_set.end = i;
		RB_BindDescriptorSets( one );
	}
}

static void RB_SubmitRenderPass( Pass& renderPass, Allocator& allocator )
{
	static cvar_t *prepass = ri.Cvar_Get( "r_devoDepthPrepass", "1", CVAR_ARCHIVE, "DevoJK: draw the map's solid surfaces into the depth buffer first, so each pixel is lit only once (same picture, faster)\n 0: off\n 1: on" );
	if ( prepass->integer && vk.renderPassIndex == RENDER_PASS_MAIN && !backEnd.isGlowPass && !backEnd.refractionFill
		&& !backEnd.viewParms.devoShadow && backEnd.viewParms.targetCube == nullptr && !( backEnd.refdef.rdflags & RDF_NOWORLDMODEL ) ) {
		int n = 0;
		for ( int i = 0; i < renderPass.numDrawItems && !n; i++ )
			n += RB_DevoPrepassItem( renderPass.drawItems[i] ) ? 1 : 0;
		if ( n ) {
			// the depth written a hair further away than the lit pass's own: the front surface
			// always passes there (less-or-equal) and writes its exact depth again
			qvkCmdSetDepthBias( vk.cmd->command_buffer, 2.0f, 0.0f, 1.0f );
			const int profPrev = vk_devo_profile_category();
			vk_devo_profile_mark( profPrev == DEVO_PROF_MAIN ? DEVO_PROF_PREPASS : profPrev );
			RB_DrawItems( renderPass.numDrawItems, renderPass.drawItems, qtrue );
			vk_devo_profile_mark( profPrev );
			RB_BindAllDescriptorSets( renderPass.drawItems[0] );
		}
	}
	RB_DrawItems ( renderPass.numDrawItems, renderPass.drawItems );
}

/*
==================
RB_RenderDrawSurfList
==================
*/
static void RB_RenderDrawSurfList( drawSurf_t *drawSurfs, int numDrawSurfs ) 
{
	void *allocMark = nullptr;


	const int estimatedNumShaderStages = 4;

	allocMark = backEndData->perFrameMemory->Mark();
	backEndData->currentPass = RB_CreatePass( *backEndData->perFrameMemory, 
		numDrawSurfs * estimatedNumShaderStages );

	// save original time for entity shader offsets
	float originalTime = backEnd.refdef.floatTime;
	
	backEnd.currentEntity	= &tr.worldEntity;
	backEnd.pc.c_surfaces	+= numDrawSurfs;

	RB_SubmitDrawSurfs( drawSurfs, numDrawSurfs, originalTime );

	RB_SubmitRenderPass(
		*backEndData->currentPass,
		*backEndData->perFrameMemory );

	backEndData->perFrameMemory->ResetTo( allocMark );
	backEndData->currentPass = nullptr;

	backEnd.refdef.floatTime = originalTime;

	// go back to the world modelview matrix
	Com_Memcpy( vk_world.modelview_transform, backEnd.viewParms.world.modelViewMatrix, 64 );

	vk_set_depthrange( DEPTH_RANGE_NORMAL );
}

#ifdef USE_PMLIGHT
/*
=================
RB_BeginDrawingLitView
=================
*/
static void RB_BeginDrawingLitSurfs( void )
{
	// we will need to change the projection matrix before drawing
	// 2D images again
	backEnd.projection2D = qfalse;

	// we will only draw a sun if there was sky rendered in this view
	backEnd.skyRenderedThisView = qfalse;

	// force depth range and viewport/scissor updates
	vk.cmd->depth_range = DEPTH_RANGE_COUNT;

	glState.faceCulling = -1;		// force face culling to set next time
}

/*
==================
RB_RenderLitSurfList
==================
*/
static void RB_RenderLitSurfList( dlight_t *dl ) 
{
	// keep using fast path sort compare on litSurfs for now, ignore fog
	const litSurf_t *litSurf;
	float			originalTime;

	// save original time for entity shader offsets
	originalTime = backEnd.refdef.floatTime;

	backEnd.currentEntity	= &tr.worldEntity;

	tess.dlightUpdateParams = qtrue;
	
	shader_t *shader;
	int entityNum, fogNum;

	shader_t	*oldShader = nullptr;
	int			oldEntityNum = -1;
	uint32_t	oldSort = MAX_UINT;
	//float		oldShaderSort = -1;
	//int		oldFogNum = -1;	

	for ( litSurf = dl->head; litSurf; litSurf = litSurf->next ) 
	{
		if ( litSurf->sort == oldSort ) {
			// fast path, same as previous sort
			rb_surfaceTable[*litSurf->surface](litSurf->surface);
			continue;
		}

		R_DecomposeLitSort( litSurf->sort, &entityNum, &shader );
		fogNum = litSurf->fogIndex;

		if ( vk.renderPassIndex == RENDER_PASS_SCREENMAP && entityNum != REFENTITYNUM_WORLD && backEnd.refdef.entities[entityNum].e.renderfx & RF_DEPTHHACK )
			continue;

		// anything BEFORE opaque is sky/portal, anything AFTER it should never have been added
		//assert( shader->sort == SS_OPAQUE );
		// !!! but MIRRORS can trip that assert, so just do this for now
		//if ( shader->sort < SS_OPAQUE )
		//	continue;

		//
		// change the tess parameters if needed
		// a "entityMergable" shader is a shader that can have surfaces from seperate
		// entities merged into a single batch, like smoke and blood puff sprites
		if ( ((oldSort ^ litSurf->sort) & ~QSORT_ENTITYNUM_MASK) || !tess.entityMergable ) 
		{
			if ( oldShader != NULL )
				RB_EndSurface();

			RB_BeginSurface( shader, fogNum, 0 );
			oldShader = shader;
		}

		oldSort = litSurf->sort;

		//
		// change the modelview matrix if needed
		//
		if ( entityNum != oldEntityNum ) 
		{
			RB_PrepareForEntity( entityNum, originalTime );

			// set up the dynamic lighting
			R_TransformDlights( 1, dl, &backEnd.ori );
			tess.dlightUpdateParams = qtrue;

			Com_Memcpy( vk_world.modelview_transform, backEnd.ori.modelViewMatrix, 64 );
			vk_update_mvp( NULL );

			oldEntityNum = entityNum;
		}

		// add the triangles for this surface
		rb_surfaceTable[*litSurf->surface](litSurf->surface);
	}

	// draw the contents of the last shader batch
	if ( oldShader != NULL )
		RB_EndSurface();

	backEnd.refdef.floatTime = originalTime;

	// go back to the world modelview matrix
	Com_Memcpy( vk_world.modelview_transform, backEnd.viewParms.world.modelViewMatrix, 64 );

	vk_set_depthrange( DEPTH_RANGE_NORMAL );
}
#endif // USE_PMLIGHT

/*
=============
RE_StretchRaw

FIXME: not exactly backend
Stretches a raw 32 bit power of 2 bitmap image over the given screen rectangle.
Used for cinematics.
=============
*/
void RE_StretchRaw ( int x, int y, int w, int h, int cols, int rows, const byte *data, int client, qboolean dirty )
{
	int			i, j;
	int			start, end;

	if (!tr.registered) {
		return;
	}

	start = 0;
	if (r_speeds->integer) {
		start = ri.Milliseconds() * ri.Cvar_VariableValue("timescale");
	}

	// make sure rows and cols are powers of 2
	for (i = 0; (1 << i) < cols; i++)
	{
		;
	}
	for (j = 0; (1 << j) < rows; j++)
	{
		;
	}

	if ((1 << i) != cols || (1 << j) != rows) {
		Com_Error(ERR_DROP, "Draw_StretchRaw: size not a power of 2: %i by %i", cols, rows);
	}

	RE_UploadCinematic( cols, rows, (byte*)data, client, dirty ); 

	if (r_speeds->integer) {
		end = ri.Milliseconds() * ri.Cvar_VariableValue("timescale");
		ri.Printf(PRINT_ALL, "RE_UploadCinematic( %i, %i ): %i msec\n", cols, rows, end - start);
	}

	tr.cinematicShader->stages[0]->bundle[0].image[0] = tr.scratchImage[client];
	RE_StretchPic(x, y, w, h, 0.5f / cols, 0.5f / rows, 1.0f - 0.5f / cols, 1.0f - 0.5 / rows, tr.cinematicShader->index);
}

/*
=============
RB_SetColor

=============
*/
const void	*RB_SetColor( const void *data ) {
	const setColorCommand_t	*cmd;

	cmd = (const setColorCommand_t *)data;

	backEnd.color2D[0] = cmd->color[0] * 255;
	backEnd.color2D[1] = cmd->color[1] * 255;
	backEnd.color2D[2] = cmd->color[2] * 255;
	backEnd.color2D[3] = cmd->color[3] * 255;

	return (const void *)(cmd + 1);
}

/*
=============
RB_StretchPic
=============
*/
const void *RB_StretchPic ( const void *data ) {
	const stretchPicCommand_t	*cmd;
	shader_t *shader;

	cmd = (const stretchPicCommand_t *)data;
	
	shader = cmd->shader;
	if ( shader != tess.shader ) {
		RB_EndSurface();
		backEnd.currentEntity = &backEnd.entity2D;
		vk_set_2d(); // set correct shader time before RB_BeginSurface() on 3D->2D transition
		RB_BeginSurface( shader, 0, 0 );
	}

#ifdef USE_VBO
	VBO_UnBind();
#endif

	vk_set_2d();

	if ( vk.bloomActive ) {
		vk_bloom();
	}

	RB_AddQuadStamp2( cmd->x, cmd->y, cmd->w, cmd->h, cmd->s1, cmd->t1, 
		cmd->s2, cmd->t2, backEnd.color2D );

	return (const void *)(cmd + 1);
}

/*
=============
RB_DrawRotatePic
=============
*/
const void *RB_RotatePic ( const void *data )
{
	const rotatePicCommand_t	*cmd;
	image_t *image;
	shader_t *shader;

	cmd = (const rotatePicCommand_t *)data;

	shader = cmd->shader;
	image = shader->stages[0]->bundle[0].image[0];

	if ( image ) {
		shader = cmd->shader;
		if ( shader != tess.shader ) {
			RB_EndSurface();
			backEnd.currentEntity = &backEnd.entity2D;
			vk_set_2d(); // set correct shader time before RB_BeginSurface() on 3D->2D transition
			RB_BeginSurface( shader, 0, 0 );
		}

		vk_set_2d();

		RB_CHECKOVERFLOW( 4, 6 );
		int numVerts = tess.numVertexes;
		int numIndexes = tess.numIndexes;

		float angle = DEG2RAD( cmd-> a );
		float s = sinf( angle );
		float c = cosf( angle );

		matrix3_t m = {
			{ c, s, 0.0f },
			{ -s, c, 0.0f },
			{ cmd->x + cmd->w, cmd->y, 1.0f }
		};

		tess.numVertexes += 4;
		tess.numIndexes += 6;

		tess.indexes[ numIndexes + 0 ] = numVerts + 3;
		tess.indexes[ numIndexes + 1 ] = numVerts + 0;
		tess.indexes[ numIndexes + 2 ] = numVerts + 2;
		tess.indexes[ numIndexes + 3 ] = numVerts + 2;
		tess.indexes[ numIndexes + 4 ] = numVerts + 0;
		tess.indexes[ numIndexes + 5 ] = numVerts + 1;

		byteAlias_t *baDest = NULL, *baSource = (byteAlias_t *)&backEnd.color2D;
		baDest = (byteAlias_t *)&tess.vertexColors[numVerts + 0]; baDest->ui = baSource->ui;
		baDest = (byteAlias_t *)&tess.vertexColors[numVerts + 1]; baDest->ui = baSource->ui;
		baDest = (byteAlias_t *)&tess.vertexColors[numVerts + 2]; baDest->ui = baSource->ui;
		baDest = (byteAlias_t *)&tess.vertexColors[numVerts + 3]; baDest->ui = baSource->ui;

		tess.xyz[ numVerts + 0 ][0] = m[0][0] * (-cmd->w) + m[2][0];
		tess.xyz[ numVerts + 0 ][1] = m[0][1] * (-cmd->w) + m[2][1];
		tess.xyz[ numVerts + 0 ][2] = 0;

		tess.xyz[ numVerts + 1 ][0] = m[2][0];
		tess.xyz[ numVerts + 1 ][1] = m[2][1];
		tess.xyz[ numVerts + 1 ][2] = 0;

		tess.xyz[ numVerts + 2 ][0] = m[1][0] * (cmd->h) + m[2][0];
		tess.xyz[ numVerts + 2 ][1] = m[1][1] * (cmd->h) + m[2][1];
		tess.xyz[ numVerts + 2 ][2] = 0;

		tess.xyz[ numVerts + 3 ][0] = m[0][0] * (-cmd->w) + m[1][0] * (cmd->h) + m[2][0];
		tess.xyz[ numVerts + 3 ][1] = m[0][1] * (-cmd->w) + m[1][1] * (cmd->h) + m[2][1];
		tess.xyz[ numVerts + 3 ][2] = 0;

		tess.texCoords[0][ numVerts + 0 ][0] = cmd->s1;
		tess.texCoords[0][ numVerts + 0 ][1] = cmd->t1;
		tess.texCoords[0][ numVerts + 1 ][0] = cmd->s2;
		tess.texCoords[0][ numVerts + 1 ][1] = cmd->t1;
		tess.texCoords[0][ numVerts + 2 ][0] = cmd->s2;
		tess.texCoords[0][ numVerts + 2 ][1] = cmd->t2;
		tess.texCoords[0][ numVerts + 3 ][0] = cmd->s1;
		tess.texCoords[0][ numVerts + 3 ][1] = cmd->t2;

		return (const void *)(cmd + 1);

	}

	return (const void *)(cmd + 1);
}

/*
=============
RB_DrawRotatePic2
=============
*/
const void *RB_RotatePic2 ( const void *data )
{
	const rotatePicCommand_t	*cmd;
	image_t *image;
	shader_t *shader;

	cmd = (const rotatePicCommand_t *)data;

	shader = cmd->shader;

	if ( shader->numUnfoggedPasses )
	{
		image = shader->stages[0]->bundle[0].image[0];

		if ( image )
		{
			shader = cmd->shader;
			if ( shader != tess.shader ) {
				RB_EndSurface();
				backEnd.currentEntity = &backEnd.entity2D;
				vk_set_2d(); // set correct shader time before RB_BeginSurface() on 3D->2D transition
				RB_BeginSurface( shader, 0, 0 );
			}

			vk_set_2d();

			RB_CHECKOVERFLOW( 4, 6 );
			int numVerts = tess.numVertexes;
			int numIndexes = tess.numIndexes;

			float angle = DEG2RAD( cmd-> a );
			float s = sinf( angle );
			float c = cosf( angle );

			matrix3_t m = {
				{ c, s, 0.0f },
				{ -s, c, 0.0f },
				{ cmd->x, cmd->y, 1.0f }
			};

			tess.numVertexes += 4;
			tess.numIndexes += 6;

			tess.indexes[ numIndexes + 0 ] = numVerts + 3;
			tess.indexes[ numIndexes + 1 ] = numVerts + 0;
			tess.indexes[ numIndexes + 2 ] = numVerts + 2;
			tess.indexes[ numIndexes + 3 ] = numVerts + 2;
			tess.indexes[ numIndexes + 4 ] = numVerts + 0;
			tess.indexes[ numIndexes + 5 ] = numVerts + 1;

			byteAlias_t *baDest = NULL, *baSource = (byteAlias_t *)&backEnd.color2D;
			baDest = (byteAlias_t *)&tess.vertexColors[numVerts + 0]; baDest->ui = baSource->ui;
			baDest = (byteAlias_t *)&tess.vertexColors[numVerts + 1]; baDest->ui = baSource->ui;
			baDest = (byteAlias_t *)&tess.vertexColors[numVerts + 2]; baDest->ui = baSource->ui;
			baDest = (byteAlias_t *)&tess.vertexColors[numVerts + 3]; baDest->ui = baSource->ui;

			tess.xyz[ numVerts + 0 ][0] = m[0][0] * (-cmd->w * 0.5f) + m[1][0] * (-cmd->h * 0.5f) + m[2][0];
			tess.xyz[ numVerts + 0 ][1] = m[0][1] * (-cmd->w * 0.5f) + m[1][1] * (-cmd->h * 0.5f) + m[2][1];
			tess.xyz[ numVerts + 0 ][2] = 0;

			tess.xyz[ numVerts + 1 ][0] = m[0][0] * (cmd->w * 0.5f) + m[1][0] * (-cmd->h * 0.5f) + m[2][0];
			tess.xyz[ numVerts + 1 ][1] = m[0][1] * (cmd->w * 0.5f) + m[1][1] * (-cmd->h * 0.5f) + m[2][1];
			tess.xyz[ numVerts + 1 ][2] = 0;

			tess.xyz[ numVerts + 2 ][0] = m[0][0] * (cmd->w * 0.5f) + m[1][0] * (cmd->h * 0.5f) + m[2][0];
			tess.xyz[ numVerts + 2 ][1] = m[0][1] * (cmd->w * 0.5f) + m[1][1] * (cmd->h * 0.5f) + m[2][1];
			tess.xyz[ numVerts + 2 ][2] = 0;

			tess.xyz[ numVerts + 3 ][0] = m[0][0] * (-cmd->w * 0.5f) + m[1][0] * (cmd->h * 0.5f) + m[2][0];
			tess.xyz[ numVerts + 3 ][1] = m[0][1] * (-cmd->w * 0.5f) + m[1][1] * (cmd->h * 0.5f) + m[2][1];
			tess.xyz[ numVerts + 3 ][2] = 0;

			tess.texCoords[0][ numVerts + 0 ][0] = cmd->s1;
			tess.texCoords[0][ numVerts + 0 ][1] = cmd->t1;
			tess.texCoords[0][ numVerts + 1 ][0] = cmd->s2;
			tess.texCoords[0][ numVerts + 1 ][1] = cmd->t1;
			tess.texCoords[0][ numVerts + 2 ][0] = cmd->s2;
			tess.texCoords[0][ numVerts + 2 ][1] = cmd->t2;
			tess.texCoords[0][ numVerts + 3 ][0] = cmd->s1;
			tess.texCoords[0][ numVerts + 3 ][1] = cmd->t2;

			return (const void *)(cmd + 1);
		}
	}

	return (const void *)(cmd + 1);
}

#ifdef USE_PMLIGHT
static void RB_LightingPass( void )
{
	dlight_t* dl;
	int	i;

#ifdef USE_VBO
	//VBO_Flush();
	//tess.allowVBO = qfalse; // for now
#endif

	tess.dlightPass = qtrue;

	for (i = 0; i < backEnd.viewParms.num_dlights; i++)
	{
		dl = &backEnd.viewParms.dlights[i];
		if (dl->head)
		{
			tess.light = dl;
			RB_RenderLitSurfList(dl);
		}
	}

	tess.dlightPass = qfalse;

	backEnd.viewParms.num_dlights = 0;
}
#endif

#ifdef USE_VK_PBR
static void vk_postfx_pass(void)
{
	if ( !vk.depth.extract.enabled )
		return;

	if ( !tr.world )
		return;

	// skip non-world, skyportals and mirrors etc
	if ( ( backEnd.refdef.rdflags & RDF_NOWORLDMODEL ) || 
		 ( backEnd.refdef.rdflags & RDF_SKYBOXPORTAL ) || 
		 backEnd.viewParms.portalView != PV_NONE )
		return;

	// (motion blur only for the player's own view, not for cubemap or other passes)
	const qboolean mainView = ( vk.renderPassIndex == RENDER_PASS_MAIN && backEnd.viewParms.targetCube == NULL ) ? qtrue : qfalse;
	if ( !mainView && !vk.ssaoActive )
		return;	// (the depth is extracted only for the motion blur then)

	vk_end_render_pass();

	// ~sunny, transition to z-prepass later
	vk_depth_extract( glConfig.vidWidth, glConfig.vidHeight );

	// DevoJK: the screen-space reflections in this frame's picture, for the next frame's
	// shiny surfaces (before the SSAO and the motion blur change the picture)
	if ( mainView )
		vk_ssr_capture();

	// extract
#ifdef USE_VK_SSAO
	vk_ssao_extract_blur();
#endif

	// blend
	vk_begin_post_blend_render_pass( vk.render_pass.postfx.blend.handle, qfalse );
#ifdef USE_VK_SSAO
	vk_ssao_blend();
#endif

	// motion blur (it reads the picture as it is now, so after the SSAO)
	if ( mainView )
		vk_motion_blur();

#ifdef USE_VK_IMGUI
	vk_set_viewport_scissor( glConfig.vidWidth, glConfig.vidHeight );
#endif
}
#endif

/*
=============
RB_DrawSurfs

=============
*/
/*
=============
RB_DrawDevoShadowViews

DevoGI: draws this frame's sun views into the shadow map, before anything else
in the frame (vk_begin_frame calls this inside the shadow map's render pass).
They were queued with the player's view; RB_DrawSurfs skips them later.
=============
*/
void RB_DrawDevoShadowViews( void )
{
	for ( int i = 0; i < backEndData->numDevoShadowCmds; i++ ) {
		const drawSurfsCommand_t *cmd = backEndData->devoShadowCmds[i];

		backEnd.refdef = cmd->refdef;
		backEnd.viewParms = cmd->viewParms;
		backEnd.hasGlowSurfaces = qfalse;
		backEnd.isGlowPass = qfalse;
		backEnd.hasRefractionSurfaces = qfalse;

#ifdef USE_VBO
		VBO_UnBind();
#endif
		RB_UpdateUniformConstants( &backEnd.refdef, &backEnd.viewParms );
		// each cascade has its own half of the shadow map: make the next draw set this
		// view's viewport and scissor (they are only re-sent when the depth range changes)
		vk.cmd->depth_range = DEPTH_RANGE_COUNT;
		Com_Memset( &vk.cmd->scissor_rect, 0, sizeof( vk.cmd->scissor_rect ) );
		// (frame timing: the sun's cascades are views 1 and 2, the near lamps' tiles 3 on)
		vk_devo_profile_mark( backEnd.viewParms.devoShadow >= 3 ? DEVO_PROF_LAMPS : DEVO_PROF_SUN );
		RB_BeginDrawingView();
		RB_RenderDrawSurfList( cmd->drawSurfs, cmd->numDrawSurfs );
		R_DevoGI_SunShadowDrawn( &backEnd.viewParms );
	}
	vk_devo_profile_mark( DEVO_PROF_OTHER );
#ifdef USE_VBO
	VBO_UnBind();
#endif
	backEndData->numDevoShadowCmds = 0;
}

const void	*RB_DrawSurfs( const void *data ) {
	const drawSurfsCommand_t	*cmd;

	cmd = (const drawSurfsCommand_t *)data;

	// DevoGI: the sun's views were already drawn at the start of the frame
	if ( cmd->viewParms.devoShadow )
		return (const void*)(cmd + 1);

	RB_EndSurface(); // finish any 2D drawing if needed

	backEnd.refdef = cmd->refdef;
	backEnd.viewParms = cmd->viewParms;

	// frame timing: the player's view, or another one (mirrors, portals, cubemaps, the HUD's 3D models)
	const qboolean profMain = ( backEnd.viewParms.portalView == PV_NONE && backEnd.viewParms.targetCube == nullptr
		&& !( backEnd.refdef.rdflags & RDF_NOWORLDMODEL ) ) ? qtrue : qfalse;
	vk_devo_profile_mark( profMain ? DEVO_PROF_MAIN : DEVO_PROF_VIEWS );

	backEnd.hasGlowSurfaces = qfalse;
	backEnd.isGlowPass = qfalse;

	backEnd.hasRefractionSurfaces = qfalse;

#ifdef USE_VBO
	VBO_UnBind();
#endif

	RB_UpdateUniformConstants( &backEnd.refdef, &backEnd.viewParms );

	// clear the z buffer, set the modelview, etc
	RB_BeginDrawingView();


#ifdef VK_CUBEMAP
	if ( backEnd.viewParms.targetCube != nullptr ) 
	{
		vk_end_render_pass();
		vk_begin_cubemap_render_pass();

		RB_RenderDrawSurfList( cmd->drawSurfs, cmd->numDrawSurfs );

		backEnd.doneSurfaces = qtrue; // for bloom
		vk_devo_profile_mark( DEVO_PROF_OTHER );

		return (const void*)(cmd + 1);
	}
#endif

	RB_RenderDrawSurfList( cmd->drawSurfs, cmd->numDrawSurfs );

#ifdef USE_VBO
	VBO_UnBind();
#endif

	RB_DrawSun( 0.1f, tr.sunShader );
	RB_ShadowFinish();
	RB_RenderFlares();

#ifdef USE_PMLIGHT
	// revisit this when implementing gpu dlights
	if ( /*vk.useFastLight &&*/ backEnd.refdef.numLitSurfs ) {
		RB_BeginDrawingLitSurfs();
		RB_LightingPass();
	}
#endif

#ifdef USE_VK_LIGHTGRID
	if ( r_showLightgrid->integer )
		vk_render_lightgrid();
#endif

	// draw main system development information (surface outlines, etc)
	R_DebugGraphics();

	if ( cmd->refdef.switchRenderPass ) {
		vk_end_render_pass();
		vk_begin_main_render_pass();
		backEnd.screenMapDone = qtrue;
	}

#ifdef USE_VK_PBR
	vk_postfx_pass();
#endif

	// refraction / distortion pass
	if ( backEnd.hasRefractionSurfaces ) {
		vk_end_render_pass();
	
		// extract/copy offscreen color attachment to make it usable as input
		vk_refraction_extract();

		backEnd.refractionFill = qtrue;	
		vk_begin_post_refraction_extract_render_pass();

		RB_RenderDrawSurfList( cmd->drawSurfs, cmd->numDrawSurfs );
		backEnd.refractionFill = qfalse;
	}

	// checked in previous RB_RenderDrawSurfList() if there is at least one glowing surface
	if ( vk.dglowActive && !( backEnd.refdef.rdflags & RDF_NOWORLDMODEL ) && backEnd.hasGlowSurfaces )
	{
		vk_devo_profile_mark( profMain ? DEVO_PROF_GLOW : DEVO_PROF_VIEWS );
		vk_end_render_pass();
		
		backEnd.isGlowPass = qtrue;
		vk_begin_dglow_extract_render_pass();

		RB_RenderDrawSurfList( cmd->drawSurfs, cmd->numDrawSurfs );
		
		vk_begin_dglow_blur();
		backEnd.isGlowPass = qfalse;
	}
	
	//TODO Maybe check for rdf_noworld stuff but q3mme has full 3d ui
	backEnd.doneSurfaces = qtrue; // for bloom
	vk_devo_profile_mark( DEVO_PROF_OTHER );

	return (const void*)(cmd + 1);
}

/*
=============
RB_DrawBuffer

=============
*/
const void	*RB_DrawBuffer( const void *data ) {
	const drawBufferCommand_t	*cmd;

	cmd = (const drawBufferCommand_t *)data;

	vk_begin_frame();

	vk_set_depthrange(DEPTH_RANGE_NORMAL);

	// force depth range and viewport/scissor updates
	vk.cmd->depth_range = DEPTH_RANGE_COUNT;

	if ( r_clear->integer && vk.clearAttachment ) {
		const vec4_t color = { 1, 0, 0.5, 1 };

		backEnd.projection2D = qtrue; // to ensure we have viewport that occupies entire window
		vk_clear_color_attachments( color );
		backEnd.projection2D = qfalse;
	}
	return (const void *)(cmd + 1);
}

/*
=============
RB_SwapBuffers

=============
*/
const void	*RB_SwapBuffers( const void *data ) {
	const swapBuffersCommand_t	*cmd;

	// finish any 2D drawing if needed
	RB_EndSurface();

	ResetGhoul2RenderableSurfaceHeap();

	// texture swapping test
	if ( r_showImages->integer ) {
		RB_ShowImages(tr.images.items, tr.images.count);
	}

	cmd = (const swapBuffersCommand_t *)data;

	tr.needScreenMap = 0;

	vk_end_frame();

	if ( backEnd.doneSurfaces && !glState.finishCalled ) {
		vk_queue_wait_idle();
	}

	if (backEnd.screenshotMask && vk.cmd->waitForFence) {
		if (backEnd.screenshotMask & SCREENSHOT_TGA && backEnd.screenshotTGA[0]) {
			R_TakeScreenshot(0, 0, gls.captureWidth, gls.captureHeight, backEnd.screenshotTGA);
			if (!backEnd.screenShotTGAsilent) {
				ri.Printf(PRINT_ALL, "Wrote %s\n", backEnd.screenshotTGA);
			}
		}
		if (backEnd.screenshotMask & SCREENSHOT_JPG && backEnd.screenshotJPG[0]) {
			R_TakeScreenshotJPEG(0, 0, gls.captureWidth, gls.captureHeight, backEnd.screenshotJPG);
			if (!backEnd.screenShotJPGsilent) {
				ri.Printf(PRINT_ALL, "Wrote %s\n", backEnd.screenshotJPG);
			}
		}
		if (backEnd.screenshotMask & SCREENSHOT_PNG && backEnd.screenshotPNG[0]) {
			R_TakeScreenshotPNG(0, 0, gls.captureWidth, gls.captureHeight, backEnd.screenshotPNG);
			if (!backEnd.screenShotPNGsilent) {
				ri.Printf(PRINT_ALL, "Wrote %s\n", backEnd.screenshotPNG);
			}
		}
		if (backEnd.screenshotMask & SCREENSHOT_AVI) {
			RB_TakeVideoFrameCmd(&backEnd.vcmd);
		}

		backEnd.screenshotJPG[0] = '\0';
		backEnd.screenshotTGA[0] = '\0';
		backEnd.screenshotPNG[0] = '\0';
		backEnd.screenshotMask = 0;
	}

	vk_present_frame();

	backEnd.projection2D = qfalse;
	backEnd.doneSurfaces = qfalse;
	backEnd.doneBloom = qfalse;
	//backEnd.drawConsole = qfalse;

	return (const void *)(cmd + 1);
}

const void	*RB_WorldEffects( const void *data )
{
	const drawBufferCommand_t	*cmd;

	cmd = (const drawBufferCommand_t *)data;

	// Always flush the tess buffer
	if ( tess.shader && tess.numIndexes )
		RB_EndSurface();

	RB_RenderWorldEffects();

	if ( tess.shader )
		RB_BeginSurface( tess.shader, tess.fogNum, 0 );

	return (const void *)(cmd + 1);
}

/*
=============
RB_ClearColor
=============
*/
static const void *RB_ClearColor( const void *data )
{
	const clearColorCommand_t* cmd = (const clearColorCommand_t*)data;

	backEnd.projection2D = qtrue;

	if ( r_fastsky->integer )
		vk_clear_color_attachments( (float*)tr.clearColor );
	else
		vk_clear_color_attachments( (float*)tr.world->fogs[tr.world->globalFog].color );

	backEnd.projection2D = qfalse;

	return (const void*)(cmd + 1);
}

#ifdef VK_CUBEMAP
/*
=============
RB_PrefilterEnvMap
=============
*/
static const void *RB_PrefilterEnvMap( const void *data )
{
	const convolveCubemapCommand_t *cmd = (const convolveCubemapCommand_t *)data;

	// finish any 2D drawing if needed
	if ( tess.numIndexes )
		RB_EndSurface();

	vk_set_2d();

	Com_Printf("prefilter cubemaps\n");

	if ( !cmd->cubemap->prefiltered_image )
		cmd->cubemap->prefiltered_image = R_CreateImage( 
			va("cubemap prefitlered - %s", cmd->cubemap->name ), 
			NULL, REF_CUBEMAP_SIZE, REF_CUBEMAP_SIZE, 
			IMGFLAG_CUBEMAP | IMGFLAG_MIPMAP, 
			VK_FORMAT_R16G16B16A16_SFLOAT, 0 );
	
	if ( !cmd->cubemap->irradiance_image )
		cmd->cubemap->irradiance_image = R_CreateImage( 
			va("cubemap irradiance - %s", cmd->cubemap->name ), 
			NULL, REF_CUBEMAP_IRRADIANCE_SIZE, REF_CUBEMAP_IRRADIANCE_SIZE, 
			IMGFLAG_CUBEMAP | IMGFLAG_MIPMAP, 
			VK_FORMAT_R32G32B32A32_SFLOAT, 0 );

#ifdef _DEBUG
	assert( cmd->cubemap->irradiance_image );
	assert( cmd->cubemap->prefiltered_image );
#endif

	vk_generate_cubemaps( cmd->cubemap );

	return (const void *)(cmd + 1);
}
#endif
/*
====================
RB_ExecuteRenderCommands
====================
*/
extern const void *R_DrawWireframeAutomap( const void *data ); //tr_world.cpp
void RB_ExecuteRenderCommands( const void *data ) {
	int		t1, t2;

	t1 = ri.Milliseconds()*ri.Cvar_VariableValue( "timescale" );

	while ( 1 ) {
		data = PADP(data, sizeof(void *));

		switch ( *(const int *)data ) {
		case RC_SET_COLOR:
			data = RB_SetColor( data );
			break;
		case RC_STRETCH_PIC:
			data = RB_StretchPic( data );
			break;
		case RC_ROTATE_PIC:
			data = RB_RotatePic( data );
			break;
		case RC_ROTATE_PIC2:
			data = RB_RotatePic2( data );
			break;
		case RC_DRAW_SURFS:
			data = RB_DrawSurfs( data );
			break;
		case RC_DRAW_BUFFER:
			data = RB_DrawBuffer( data );
			break;
		case RC_SWAP_BUFFERS:
			data = RB_SwapBuffers( data );
			break;
		case RC_VIDEOFRAME:
			data = RB_TakeVideoFrameCmd( data );
			break;
		case RC_WORLD_EFFECTS:
			data = RB_WorldEffects( data );
			break;
		case RC_AUTO_MAP:
			data = R_DrawWireframeAutomap(data);
			break;
#ifdef VK_CUBEMAP
		case RC_CONVOLVECUBEMAP:
			data = RB_PrefilterEnvMap( data );
			break;
#endif
		case RC_CLEARCOLOR:
			data = RB_ClearColor(data);
			break;
		case RC_END_OF_LIST:
		default:
			// stop rendering
			vk_end_frame();
			t2 = ri.Milliseconds()*ri.Cvar_VariableValue( "timescale" );
			backEnd.pc.msec = t2 - t1;
			return;
		}
	}

}