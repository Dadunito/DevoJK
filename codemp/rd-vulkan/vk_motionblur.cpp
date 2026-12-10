/*
===========================================================================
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

/*
Motion blur for the player's view (r_motionBlur 1), after "A Reconstruction Filter for
Plausible Motion Blur" (McGuire, Hennessy, Bukowski, Osman, I3D 2012):

1. velocity  - each pixel's motion on screen since the previous frame: the spot is put
               back into the world from its depth and projected with the previous frame's
               camera (the camera's share); spots on a moving player or NPC are also moved
               back by that model's own motion (the model's share). r_motionBlurCamera,
               r_motionBlurCharacters and r_motionBlurPlayer (the player's own model in
               third person) set how strong each is
2. tile      - the longest motion in each tile of tile_size x tile_size pixels
3. neighbour - the longest of each tile and its eight neighbours
4. gather    - r_motionBlurSamples samples along that motion, weighted by depth and by
               how far each sample's own motion reaches
5. copy      - the result back into the main colour buffer

The blur is as long as the motion during r_motionBlurShutter milliseconds, so it looks
the same at any frame rate. It runs after the world and its translucent surfaces and
before the HUD, so the HUD stays sharp.
*/

#define MB_MAX_ENTS		64

static struct {
	qboolean		valid;
	const void		*world;
	int				time;
	vec3_t			origin;
	float			clip[16];		// previous projection * view (column-major)
	int				numEnts;
	const void		*entKey[MB_MAX_ENTS];
	vec3_t			entOrigin[MB_MAX_ENTS];
	float			entDist[MB_MAX_ENTS];		// from the camera
	const void		*ownKey;					// the player's own model last frame
} mbPrev;

// column-major 4x4: out = a * b
static void MB_Mul( const float *a, const float *b, float *out )
{
	for ( int c = 0; c < 4; c++ ) {
		for ( int r = 0; r < 4; r++ ) {
			out[c * 4 + r] = a[0 * 4 + r] * b[c * 4 + 0] + a[1 * 4 + r] * b[c * 4 + 1]
				+ a[2 * 4 + r] * b[c * 4 + 2] + a[3 * 4 + r] * b[c * 4 + 3];
		}
	}
}

// inverse of a rotation + translation (the world-to-eye matrix)
static void MB_RigidInverse( const float *m, float *out )
{
	for ( int c = 0; c < 3; c++ ) {
		for ( int r = 0; r < 3; r++ )
			out[c * 4 + r] = m[r * 4 + c];
		out[c * 4 + 3] = 0.0f;
	}
	for ( int r = 0; r < 3; r++ )
		out[12 + r] = -( out[0 * 4 + r] * m[12] + out[1 * 4 + r] * m[13] + out[2 * 4 + r] * m[14] );
	out[15] = 1.0f;
}

static void MB_TransformPoint( const float *m, const vec3_t in, vec3_t out )
{
	for ( int r = 0; r < 3; r++ )
		out[r] = m[0 * 4 + r] * in[0] + m[1 * 4 + r] * in[1] + m[2 * 4 + r] * in[2] + m[12 + r];
}

static void MB_TransformDir( const float *m, const vec3_t in, vec3_t out )
{
	for ( int r = 0; r < 3; r++ )
		out[r] = m[0 * 4 + r] * in[0] + m[1 * 4 + r] * in[1] + m[2 * 4 + r] * in[2];
}

// the projection as the Vulkan pipelines use it (y flipped), times the world-to-eye matrix
static void MB_CurrentClip( float *out )
{
	float proj[16];
	Com_Memcpy( proj, backEnd.viewParms.projectionMatrix, sizeof( proj ) );
	proj[5] = -proj[5];
	MB_Mul( proj, backEnd.viewParms.world.modelViewMatrix, out );
}

static qboolean MB_IsMover( const refEntity_t *e )
{
	return e->reType == RT_MODEL && e->ghoul2 != NULL
		&& !( e->renderfx & ( RF_FIRST_PERSON | RF_DEPTHHACK | RF_THIRD_PERSON ) ) ? qtrue : qfalse;
}

typedef struct {
	const refEntity_t	*e;
	vec3_t				move;
	float				dist;
	qboolean			own;
} mbMover_t;

static int MB_CompareMovers( const void *a, const void *b )
{
	const float da = ( (const mbMover_t *)a )->dist, db = ( (const mbMover_t *)b )->dist;
	return da < db ? -1 : da > db ? 1 : 0;
}

static void MB_AddSphere( float *data, int *count, const float *mv, const vec3_t centre, float radius,
	const vec3_t moveEye, qboolean own )
{
	if ( *count >= MB_MAX_SPHERES )
		return;
	float *sphere = data + *count * 4;
	float *move = data + MB_MAX_SPHERES * 4 + *count * 4;
	vec3_t eye;
	MB_TransformPoint( mv, centre, eye );
	sphere[0] = eye[0]; sphere[1] = eye[1]; sphere[2] = eye[2]; sphere[3] = radius;
	move[0] = moveEye[0]; move[1] = moveEye[1]; move[2] = moveEye[2]; move[3] = own ? 1.0f : 0.0f;
	( *count )++;
}

/*
The moving models of this frame, matched to the previous frame by their model instance,
nearest first, each as two spheres (body and legs) with its own motion. The player's own
model in third person is the model close in front of the camera that moved along with it,
or kept its distance to it (the camera swinging around it), or was the own model last
frame; it is kept even when standing still, so turning the camera around it, however
fast, doesn't blur it either.
*/
static int MB_SetMovers( float *data, const float *mv )
{
	static mbMover_t movers[MB_MAX_ENTS];
	int numMovers = 0;

	vec3_t camMove;
	VectorSubtract( backEnd.viewParms.ori.origin, mbPrev.origin, camMove );
	const float camLen = VectorLength( camMove );

	int own = -1;
	float ownDist = 256.0f;
	qboolean ownKept = qfalse;

	for ( int i = 0; i < backEnd.refdef.num_entities && numMovers < MB_MAX_ENTS; i++ ) {
		const refEntity_t *e = &backEnd.refdef.entities[i].e;
		if ( !MB_IsMover( e ) )
			continue;
		for ( int j = 0; j < mbPrev.numEnts; j++ ) {
			if ( mbPrev.entKey[j] != e->ghoul2 )
				continue;
			mbMover_t *m = &movers[numMovers];
			VectorSubtract( e->origin, mbPrev.entOrigin[j], m->move );
			const float len = VectorLength( m->move );
			if ( len > 256.0f )
				break;		// a respawn or teleport
			m->e = e;
			m->own = qfalse;
			m->dist = Distance( e->origin, backEnd.viewParms.ori.origin );

			// the player's own model: close, in front, moving with the camera
			vec3_t dir, diff;
			VectorSubtract( e->origin, backEnd.viewParms.ori.origin, dir );
			VectorSubtract( m->move, camMove, diff );
			const qboolean kept = e->ghoul2 == mbPrev.ownKey ? qtrue : qfalse;
			if ( m->dist < 256.0f && m->dist > 1.0f
				&& DotProduct( dir, backEnd.viewParms.ori.axis[0] ) > 0.5f * m->dist
				&& ( kept
					|| VectorLength( diff ) <= 0.5f * Q_max( len, camLen ) + 4.0f
					|| fabsf( m->dist - mbPrev.entDist[j] ) < 8.0f )
				&& ( kept || ( !ownKept && m->dist < ownDist ) ) ) {
				ownDist = m->dist;
				ownKept = kept;
				own = numMovers;
			}

			if ( len >= 0.25f || own == numMovers )
				numMovers++;
			break;
		}
	}

	mbPrev.ownKey = NULL;
	if ( own >= 0 ) {
		movers[own].own = qtrue;
		mbPrev.ownKey = movers[own].e->ghoul2;
	}
	qsort( movers, numMovers, sizeof( movers[0] ), MB_CompareMovers );

	int count = 0;
	for ( int i = 0; i < numMovers && count + 2 <= MB_MAX_SPHERES; i++ ) {
		const mbMover_t *m = &movers[i];
		if ( !m->own && VectorLength( m->move ) < 0.25f )
			continue;
		const float scale = m->e->modelScale[2] > 0.0f ? m->e->modelScale[2] : 1.0f;
		vec3_t moveEye, body, legs;
		MB_TransformDir( mv, m->move, moveEye );
		VectorCopy( m->e->origin, body );
		body[2] += 14.0f * scale;
		VectorCopy( m->e->origin, legs );
		legs[2] -= 12.0f * scale;
		MB_AddSphere( data, &count, mv, body, 30.0f * scale, moveEye, m->own );
		MB_AddSphere( data, &count, mv, legs, 18.0f * scale, moveEye, m->own );
	}
	return count;
}

static void MB_RememberFrame( const float *clip )
{
	mbPrev.valid = qtrue;
	mbPrev.world = tr.world;
	mbPrev.time = backEnd.refdef.time;
	VectorCopy( backEnd.viewParms.ori.origin, mbPrev.origin );
	Com_Memcpy( mbPrev.clip, clip, sizeof( mbPrev.clip ) );

	mbPrev.numEnts = 0;
	for ( int i = 0; i < backEnd.refdef.num_entities && mbPrev.numEnts < MB_MAX_ENTS; i++ ) {
		const refEntity_t *e = &backEnd.refdef.entities[i].e;
		if ( !MB_IsMover( e ) )
			continue;
		mbPrev.entKey[mbPrev.numEnts] = e->ghoul2;
		VectorCopy( e->origin, mbPrev.entOrigin[mbPrev.numEnts] );
		mbPrev.entDist[mbPrev.numEnts] = Distance( e->origin, backEnd.viewParms.ori.origin );
		mbPrev.numEnts++;
	}
}

static void MB_BeginPass( vkRenderPass_t *rp, VkFramebuffer fb, uint32_t width, uint32_t height )
{
	vk.renderWidth = width;
	vk.renderHeight = height;
	vk.renderScaleX = vk.renderScaleY = 1.0f;
	vk_begin_render_pass( rp->handle, fb, qfalse, width, height );
	vk_set_viewport_scissor( width, height );
}

static void MB_Draw( VkPipeline pipeline, const VkDescriptorSet *sets, uint32_t numSets, const vkMotionBlur_t *push )
{
	qvkCmdBindPipeline( vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
	qvkCmdBindDescriptorSets( vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.motionBlur.pipeline_layout, 0, numSets, sets, 0, NULL );
	qvkCmdPushConstants( vk.cmd->command_buffer, vk.motionBlur.pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof( *push ), push );
	qvkCmdDraw( vk.cmd->command_buffer, 4, 1, 0, 0 );
}

// the main view's pipeline, descriptor sets, push constants and dynamic state, as they were
static void MB_RestoreState( void )
{
	vk.cmd->depth_range = DEPTH_RANGE_COUNT;
	Com_Memset( &vk.cmd->scissor_rect, 0, sizeof( vk.cmd->scissor_rect ) );

	if ( vk.cmd->last_pipeline == VK_NULL_HANDLE )
		return;

	qvkCmdBindPipeline( vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.cmd->last_pipeline );
	vk_update_mvp( NULL );

	uint32_t offsets[VK_DESC_UNIFORM_COUNT], offset_count;
	for ( uint32_t i = 0; i < ( ( vk.maxBoundDescriptorSets >= VK_DESC_COUNT ) ? VK_DESC_COUNT : 4 ); i++ ) {
		if ( vk.cmd->descriptor_set.current[i] == VK_NULL_HANDLE )
			continue;
		if ( i == VK_DESC_UNIFORM ) {
			offset_count = 0;
			offsets[offset_count++] = vk.cmd->descriptor_set.offset[VK_DESC_UNIFORM_MAIN_BINDING];
			offsets[offset_count++] = vk.cmd->descriptor_set.offset[VK_DESC_UNIFORM_CAMERA_BINDING];
			offsets[offset_count++] = vk.cmd->descriptor_set.offset[VK_DESC_UNIFORM_LIGHT_BINDING];
			offsets[offset_count++] = vk.cmd->descriptor_set.offset[VK_DESC_UNIFORM_ENTITY_BINDING];
			offsets[offset_count++] = vk.cmd->descriptor_set.offset[VK_DESC_UNIFORM_BONES_BINDING];
			offsets[offset_count++] = vk.cmd->descriptor_set.offset[VK_DESC_UNIFORM_FOGS_BINDING];
			offsets[offset_count++] = vk.cmd->descriptor_set.offset[VK_DESC_UNIFORM_GLOBAL_BINDING];
			qvkCmdBindDescriptorSets( vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.pipeline_layout, i, 1, &vk.cmd->descriptor_set.current[i], offset_count, offsets );
		} else {
			qvkCmdBindDescriptorSets( vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.pipeline_layout, i, 1, &vk.cmd->descriptor_set.current[i], 0, NULL );
		}
	}
}

/*
Called inside the post-processing blend pass (vk_postfx_pass) once the world is drawn,
with the eye depth already extracted. Leaves the blend pass open again for whatever the
view draws next.
*/
void vk_motion_blur( void )
{
	if ( !vk.motionBlurActive )
		return;

	float clip[16];
	MB_CurrentClip( clip );

	const int dt = backEnd.refdef.time - mbPrev.time;
	const qboolean usable = mbPrev.valid && mbPrev.world == tr.world && dt > 0 && dt < 250
		&& Distance( mbPrev.origin, backEnd.viewParms.ori.origin ) < 256.0f
		&& r_motionBlurShutter->value > 0.0f ? qtrue : qfalse;

	if ( !usable ) {
		MB_RememberFrame( clip );
		MB_RestoreState();	// (the depth extraction bound its own pipeline)
		return;
	}

	vkMotionBlur_t push;
	Com_Memset( &push, 0, sizeof( push ) );

	// previous clip = previous projection * previous view * inverse of this view (rows x, y, w)
	const float *mv = backEnd.viewParms.world.modelViewMatrix;
	float inv[16], m[16];
	MB_RigidInverse( mv, inv );
	MB_Mul( mbPrev.clip, inv, m );
	for ( int c = 0; c < 4; c++ ) {
		push.prev_x[c] = m[c * 4 + 0];
		push.prev_y[c] = m[c * 4 + 1];
		push.prev_w[c] = m[c * 4 + 3];
	}

	// eye position from the pixel and its depth (see global.h)
	const float *p = backEnd.viewParms.projectionMatrix;
	push.eye[0] = p[0] != 0.0f ? 1.0f / p[0] : 1.0f;			// ax
	push.eye[1] = p[0] != 0.0f ? -p[12] / p[0] : 0.0f;			// cx
	push.eye[2] = p[5] != 0.0f ? -1.0f / p[5] : 1.0f;			// ay (y is flipped)

	push.strength[0] = Com_Clamp( 0.0f, 2.0f, r_motionBlurCamera->value );
	push.strength[1] = Com_Clamp( 0.0f, 6.0f, r_motionBlurCharacters->value );
	push.strength[2] = Com_Clamp( 0.0f, 2.0f, r_motionBlurPlayer->value );

	// the motion during the shutter time, whatever the frame rate
	push.params[1] = Com_Clamp( 0.0f, 1.5f, r_motionBlurShutter->value / (float)dt );
	push.params[2] = (float)vk.motionBlur.tile_size;
	push.params[3] = (float)Com_Clampi( 4, 32, r_motionBlurSamples->integer );

	// this frame's moving models, in its own slice of the buffer
	const uint32_t modelsOffset = vk.cmd_index * vk.motionBlur.models_stride;
	push.eye[3] = (float)MB_SetMovers( (float *)( vk.motionBlur.models.buffer_ptr + modelsOffset ), mv );
	MB_RememberFrame( clip );

	const int profPrev = vk_devo_profile_category();
	vk_devo_profile_mark( DEVO_PROF_POST );

	const uint32_t width = glConfig.vidWidth;
	const uint32_t height = glConfig.vidHeight;
	VkDescriptorSet sets[4];

	vk_end_render_pass();	// the blend pass

	// 1. velocity
	MB_BeginPass( &vk.render_pass.motionBlur.velocity, vk.motionBlur.velocity.framebuffer, width, height );
	qvkCmdBindPipeline( vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.motionBlur.velocity_pipeline );
	qvkCmdBindDescriptorSets( vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.motionBlur.velocity_layout, 0, 1, &vk.depth.extract.descriptor, 0, NULL );
	qvkCmdBindDescriptorSets( vk.cmd->command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.motionBlur.velocity_layout, 1, 1, &vk.motionBlur.models.descriptor, 1, &modelsOffset );
	qvkCmdPushConstants( vk.cmd->command_buffer, vk.motionBlur.velocity_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof( push ), &push );
	qvkCmdDraw( vk.cmd->command_buffer, 4, 1, 0, 0 );
	vk_end_render_pass();

	// 2. tiles
	MB_BeginPass( &vk.render_pass.motionBlur.velocity, vk.motionBlur.tile.framebuffer, vk.motionBlur.tile_width, vk.motionBlur.tile_height );
	sets[0] = vk.motionBlur.velocity.descriptor;
	MB_Draw( vk.motionBlur.tile_pipeline, sets, 1, &push );
	vk_end_render_pass();

	// 3. neighbours
	MB_BeginPass( &vk.render_pass.motionBlur.velocity, vk.motionBlur.neighbor.framebuffer, vk.motionBlur.tile_width, vk.motionBlur.tile_height );
	sets[0] = vk.motionBlur.tile.descriptor;
	MB_Draw( vk.motionBlur.neighbor_pipeline, sets, 1, &push );
	vk_end_render_pass();

	// 4. gather
	MB_BeginPass( &vk.render_pass.motionBlur.result, vk.motionBlur.result.framebuffer, width, height );
	sets[0] = vk.color_descriptor;
	sets[1] = vk.motionBlur.velocity.descriptor;
	sets[2] = vk.motionBlur.neighbor.descriptor;
	sets[3] = vk.depth.extract.descriptor;
	MB_Draw( vk.motionBlur.gather_pipeline, sets, 4, &push );
	vk_end_render_pass();

	// 5. back into the main colour buffer
	vk_begin_post_blend_render_pass( vk.render_pass.postfx.blend.handle, qfalse );
	vk_set_viewport_scissor( width, height );
	sets[0] = vk.motionBlur.result.descriptor;
	MB_Draw( vk.motionBlur.copy_pipeline, sets, 1, &push );

	MB_RestoreState();
	vk_devo_profile_mark( profPrev );
}

/*
DevoJK: screen-space reflections, the copy they look into.

A shiny floor reflects what is really in the room: a lamp on the wall shows right under
the lamp, and the reflection stays put as the camera moves. The cubemaps can't give that -
each is one picture of the room taken from one spot, and moved to any other spot it lands
skewed and stretched (on duel2's walkway the lamps' reflections slid across the floor).
The screen itself knows where everything is: each pixel's colour and its depth. So once
the world is drawn, its picture and its eye depth are copied here; on the next frame the
shiny surfaces follow their reflected ray through that copy (DevoSSR in gen_frag) and take
the colour where the ray goes behind what the screen showed. Where the screen didn't show
it - off the edges, behind the camera, hidden - the cubemap's reflection stays.

Last frame's picture, not this frame's: this frame is still being drawn while the shiny
surfaces need it. The camera of that frame is kept with it, so every point is looked up
where it was then; one frame late is too short to see.

Called from vk_postfx_pass for the player's own view, outside any render pass (the main
pass and the depth extraction have just ended).
*/
static void SSR_Copy( VkCommandBuffer cb, VkImage from, VkImage to )
{
	VkImageCopy region;
	Com_Memset( &region, 0, sizeof( region ) );
	region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.srcSubresource.layerCount = 1;
	region.dstSubresource = region.srcSubresource;
	region.extent.width = glConfig.vidWidth;
	region.extent.height = glConfig.vidHeight;
	region.extent.depth = 1;

	// (both are read by shaders the rest of the time)
	vk_record_image_layout_transition( cb, from, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 0 );
	vk_record_image_layout_transition( cb, to, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0 );
	qvkCmdCopyImage( cb, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region );
	vk_record_image_layout_transition( cb, from, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0 );
	vk_record_image_layout_transition( cb, to, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0 );
}

void vk_ssr_capture( void )
{
	if ( !vk.ssrActive || !vk.ssr.color_image || !vk.ssr.depth_image )
		return;

	SSR_Copy( vk.cmd->command_buffer, vk.color_image, vk.ssr.color_image );
	SSR_Copy( vk.cmd->command_buffer, vk.depth.extract.image, vk.ssr.depth_image );

	MB_CurrentClip( vk.ssr.clip );
	vk.ssr.world = tr.world;
	vk.ssr.valid = qtrue;
}
