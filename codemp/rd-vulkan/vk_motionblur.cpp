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
	if ( !vk.motionBlurActive ) {
		// (the depth extraction and the reflections bound their own pipelines)
		if ( vk.ssrActive )
			MB_RestoreState();
		return;
	}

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
	// (fullrender: twice the setting's most, for one picture the time doesn't matter)
	push.params[3] = R_DevoFullRender_Active() ? 64.0f : (float)Com_Clampi( 4, 32, r_motionBlurSamples->integer );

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
DevoJK: screen-space reflections.

A shiny floor reflects what is really in the room: a lamp on the wall shows right under
the lamp, and the reflection stays put as the camera moves. The cubemaps can't give that -
each is one picture of the room taken from one spot. The screen itself knows where
everything is: each pixel's colour and its depth. So once the world is drawn:

1. picture - the frame, shrunk to half, a quarter and an eighth of the screen's size
2. trace   - at a part of the screen's size (r_devoRTQuality), every pixel's reflected
             ray is shot into the map's triangles; where it meets something in view, the
             picture there is the reflection, elsewhere what the ray found (ssr_rays.frag,
             tr_devo_rt.cpp; at first these were screen-space reflections, which followed
             the rays across the picture alone)
3. blur    - that result blurred along x and along y, staying on each surface
             (ssr_blur.frag)
4. history - blended into the reflections of the frames before, so nothing flickers as the
             camera moves (ssr_history.frag)

The next frame's shiny surfaces look the finished reflection up at their own place
(DevoSSR in gen_frag). Where there is none - the ray left the screen, or the thing was
hidden - they show the cubemap's soft light, without its picture. Glass isn't in the depth
image: it follows its own rays in the shrunk picture (DevoGlassSSR).

The rays used to be followed in the surfaces' own shader. Whether a ray found something is
a yes or no, different from one pixel to the next, and nothing after that shader could
smooth it: hard edges, squares where floor tiles differ in roughness, streaks on walls. A
finished image can be blurred as a whole; and it costs one ray for every four pixels,
however many surfaces are drawn over each other.

One frame late: this frame is still being drawn while its surfaces need the reflections.
That frame's camera is kept with it, so every spot is looked up where it was then.

Called from vk_postfx_pass for the player's own view, outside any render pass (the main
pass and the depth extraction have just ended).
*/

// a barrier on the SSR picture between the copy's steps
static void SSR_Barrier( VkCommandBuffer cb, VkImage image, VkImageLayout from, VkImageLayout to,
	VkAccessFlags srcAccess, VkAccessFlags dstAccess, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage )
{
	VkImageMemoryBarrier b;
	Com_Memset( &b, 0, sizeof( b ) );
	b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	b.srcAccessMask = srcAccess;
	b.dstAccessMask = dstAccess;
	b.oldLayout = from;
	b.newLayout = to;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	b.subresourceRange.levelCount = 1;
	b.subresourceRange.layerCount = 1;
	qvkCmdPipelineBarrier( cb, srcStage, dstStage, 0, 0, NULL, 0, NULL, 1, &b );
}

// a rectangle of one image shrunk into a rectangle of another (or of the same one),
// each pixel the blend of the ones it covers
static void SSR_Blit( VkCommandBuffer cb, VkImage src, VkImageLayout srcLayout, int sx, int sy, int sw, int sh,
	VkImage dst, VkImageLayout dstLayout, int dx, int dy, int dw, int dh )
{
	VkImageBlit r;
	Com_Memset( &r, 0, sizeof( r ) );
	r.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	r.srcSubresource.layerCount = 1;
	r.dstSubresource = r.srcSubresource;
	r.srcOffsets[0].x = sx;		 r.srcOffsets[0].y = sy;		r.srcOffsets[0].z = 0;
	r.srcOffsets[1].x = sx + sw; r.srcOffsets[1].y = sy + sh;	r.srcOffsets[1].z = 1;
	r.dstOffsets[0].x = dx;		 r.dstOffsets[0].y = dy;		r.dstOffsets[0].z = 0;
	r.dstOffsets[1].x = dx + dw; r.dstOffsets[1].y = dy + dh;	r.dstOffsets[1].z = 1;
	qvkCmdBlitImage( cb, src, srcLayout, dst, dstLayout, 1, &r, VK_FILTER_LINEAR );
}

/*
The picture for the reflections is kept small and blurred: the frame shrunk to half the
screen's size, that shrunk to a quarter, and that to an eighth, each step blending 2x2
pixels into one (going straight from the whole screen to an eighth would skip pixels, and
a thin lamp could flicker in and out). The three sit in one image - the half on top, the
quarter and the eighth side by side below - so the trace reads them through one texture,
the smaller ones for things farther away.
*/
static void SSR_ShrinkPicture( VkCommandBuffer cb )
{
	const VkImage pic = vk.ssr.color_image;
	const int w1 = vk.ssr.w1, h1 = vk.ssr.h1, w2 = vk.ssr.w2, h2 = vk.ssr.h2, w3 = vk.ssr.w3, h3 = vk.ssr.h3;

	vk_record_image_layout_transition( cb, vk.color_image, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 0 );
	SSR_Barrier( cb, pic, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
		VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT );

	SSR_Blit( cb, vk.color_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 0, glConfig.vidWidth, glConfig.vidHeight,
		pic, VK_IMAGE_LAYOUT_GENERAL, 0, 0, w1, h1 );
	SSR_Barrier( cb, pic, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
		VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT );
	SSR_Blit( cb, pic, VK_IMAGE_LAYOUT_GENERAL, 0, 0, w1, h1, pic, VK_IMAGE_LAYOUT_GENERAL, 0, h1, w2, h2 );
	SSR_Barrier( cb, pic, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
		VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT );
	SSR_Blit( cb, pic, VK_IMAGE_LAYOUT_GENERAL, 0, h1, w2, h2, pic, VK_IMAGE_LAYOUT_GENERAL, w2, h1, w3, h3 );

	SSR_Barrier( cb, pic, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT );
	vk_record_image_layout_transition( cb, vk.color_image, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0 );
}

// one full-screen pass of the reflections: reads the depth and one image, draws into another
// (history: the frames before, only for the last pass; rays: the map's triangles, only for
// the ray-traced trace)
static void SSR_Pass( VkPipeline pipeline, VkDescriptorSet source, VkDescriptorSet history, VkFramebuffer target, const vkSSR_t *push,
	VkDescriptorSet rays = VK_NULL_HANDLE, VkDescriptorSet light = VK_NULL_HANDLE,
	VkDescriptorSet models = VK_NULL_HANDLE, uint32_t modelsOffset = 0 )
{
	const VkDescriptorSet sets[5] = { vk.depth.extract.descriptor, source, history, rays, light };
	VkCommandBuffer cb = vk.cmd->command_buffer;

	MB_BeginPass( &vk.render_pass.ssr, target, vk.ssr.w1, vk.ssr.h1 );
	qvkCmdBindPipeline( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline );
	qvkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.ssr.pipeline_layout, 0, rays ? 5 : 3, sets, 0, NULL );
	if ( models )
		qvkCmdBindDescriptorSets( cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.ssr.pipeline_layout, 5, 1, &models, 1, &modelsOffset );
	qvkCmdPushConstants( cb, vk.ssr.pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof( *push ), push );
	qvkCmdDraw( cb, 4, 1, 0, 0 );
	vk_end_render_pass();
}

// the rays' test view (r_devoRTView): what they found, stretched over the whole screen
// in place of the picture (the reflections' own image is smaller, see r_devoRTQuality)
static void SSR_ShowRays( VkCommandBuffer cb )
{
	SSR_Barrier( cb, vk.ssr.result.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT );
	vk_record_image_layout_transition( cb, vk.color_image, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0 );
	SSR_Blit( cb, vk.ssr.result.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 0, vk.ssr.w1, vk.ssr.h1,
		vk.color_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, glConfig.vidWidth, glConfig.vidHeight );
	vk_record_image_layout_transition( cb, vk.color_image, VK_IMAGE_ASPECT_COLOR_BIT,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0 );
	SSR_Barrier( cb, vk.ssr.result.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT );
}

// called from vk_end_frame after bloom, before a screenshot and the gamma pass: the rays'
// test view over the finished picture. The pass drawing the picture ends first - with
// anti-aliasing, ending it writes the whole picture again, so the view must come after
// that. The rest of the frame expects a render pass to be open: an empty one is opened
// on the reflections' own scratch image (the blur's, made again every frame)
void vk_ssr_show_rays( void )
{
	if ( !vk.ssr.showRays || !vk.ssr.result.image )
		return;
	vk.ssr.showRays = qfalse;
	vk_end_render_pass();
	SSR_ShowRays( vk.cmd->command_buffer );
	MB_BeginPass( &vk.render_pass.ssr, vk.ssr.blur.framebuffer, vk.ssr.w1, vk.ssr.h1 );
}

void vk_ssr_capture( void )
{
	if ( !vk.ssrActive || !vk.ssr.color_image || !vk.ssr.result.image )
		return;
	// (no rays on this map yet: the surfaces show their cubemaps alone)
	if ( !vk_devo_rt_ready() || !vk.ssr.rays_pipeline ) {
		vk.ssr.valid = qfalse;
		return;
	}

	const int profPrev = vk_devo_profile_category();
	vk_devo_profile_mark( DEVO_PROF_POST );

	SSR_ShrinkPicture( vk.cmd->command_buffer );

	vkSSR_t push;
	Com_Memset( &push, 0, sizeof( push ) );

	// eye position from the pixel and its depth (see global.h)
	const float *p = backEnd.viewParms.projectionMatrix;
	push.eye[0] = p[0] != 0.0f ? 1.0f / p[0] : 1.0f;			// ax
	push.eye[1] = p[0] != 0.0f ? -p[12] / p[0] : 0.0f;			// cx
	push.eye[2] = p[5] != 0.0f ? -1.0f / p[5] : 1.0f;			// ay (y is flipped)
	// where the largest picture ends in the shrunk picture's image
	push.eye[3] = (float)vk.ssr.h1 / (float)( vk.ssr.h1 + vk.ssr.h2 );

	// the world's up, seen from the eye
	const float *mv = backEnd.viewParms.world.modelViewMatrix;
	push.up[0] = mv[8];
	push.up[1] = mv[9];
	push.up[2] = mv[10];
	// w: 1 while fullrender makes a picture: the rays reach further and look at more of
	// the map, and the reflections come out sharper (ssr_rays.frag, ssr_blur.frag)
	push.up[3] = R_DevoFullRender_Active() ? 1.0f : 0.0f;

	// the rays' steps start elsewhere every frame (the golden ratio spreads them evenly)
	vk.ssr.frame = ( vk.ssr.frame + 1 ) & 63;
	push.params[2] = vk.ssr.frame * 0.61803399f;

	// the last frame's camera, seen from this one (as in vk_motion_blur), and this frame's
	// share in the blend: about a seventh of a second of frames, at least five of them.
	// All of it after a pause, on another map, or when the view jumped
	const VkDescriptorSet before = vk.ssr.history[vk.ssr.current].descriptor;
	const int dt = backEnd.refdef.time - vk.ssr.time;
	float inv[16], m[16];
	MB_RigidInverse( backEnd.viewParms.world.modelViewMatrix, inv );
	MB_Mul( vk.ssr.clip, inv, m );
	for ( int c = 0; c < 4; c++ ) {
		push.prev_x[c] = m[c * 4 + 0];
		push.prev_y[c] = m[c * 4 + 1];
		push.prev_w[c] = m[c * 4 + 3];
	}
	push.params[3] = 1.0f;
	if ( vk.ssr.valid && vk.ssr.world == tr.world && dt >= 0 && dt < 250
		&& Distance( vk.ssr.origin, backEnd.viewParms.ori.origin ) < 256.0f )
		push.params[3] = Com_Clamp( 0.05f, 0.2f, dt / 150.0f );

	{
		// ray-traced (tr_devo_rt.cpp): the rays are shot into the map, so they need the way
		// from eye space into the world - for this pass in prev_x/y/w (rows of a 3x4 matrix),
		// which the history pass needs back as they were. params.x: the test view
		vkSSR_t rays = push;
		const float *mvr = backEnd.viewParms.world.modelViewMatrix;
		float eyeToWorld[16];
		MB_RigidInverse( mvr, eyeToWorld );
		for ( int r = 0; r < 3; r++ ) {
			float *row = r == 0 ? rays.prev_x : r == 1 ? rays.prev_y : rays.prev_w;
			for ( int c = 0; c < 4; c++ )
				row[c] = eyeToWorld[c * 4 + r];
		}
		rays.params[0] = (float)Com_Clamp( 0, 3, r_devoRTView->integer );
		vk_devo_profile_mark( DEVO_PROF_RAYS );
		uint32_t modelsOffset;
		const VkDescriptorSet models = vk_devo_rt_models( &modelsOffset );
		if ( models )
			SSR_Pass( vk.ssr.rays_pipeline, vk.ssr.color_descriptor, before, vk.ssr.result.framebuffer, &rays,
				vk_devo_rt_set(), vk_devo_rt_light_set(), models, modelsOffset );
		vk_devo_profile_mark( DEVO_PROF_POST );
		// (shown at the frame's end, vk_ssr_show_rays: the rest of the frame still draws
		// over the picture here - with anti-aliasing it is written again as a whole)
		vk.ssr.showRays = r_devoRTView->integer ? qtrue : qfalse;
	}

	// (the direction only: the shader decides how wide, see ssr_blur.frag)
	push.params[0] = 1.0f;
	SSR_Pass( vk.ssr.blur_pipeline, vk.ssr.result.descriptor, before, vk.ssr.blur.framebuffer, &push );
	push.params[0] = 0.0f;
	push.params[1] = 1.0f;
	SSR_Pass( vk.ssr.blur_pipeline, vk.ssr.blur.descriptor, before, vk.ssr.result.framebuffer, &push );

	vk.ssr.current ^= 1;
	SSR_Pass( vk.ssr.history_pipeline, vk.ssr.result.descriptor, before, vk.ssr.history[vk.ssr.current].framebuffer, &push );

	MB_CurrentClip( vk.ssr.clip );
	vk.ssr.world = tr.world;
	vk.ssr.time = backEnd.refdef.time;
	VectorCopy( backEnd.viewParms.ori.origin, vk.ssr.origin );
	vk.ssr.valid = qtrue;

	vk_devo_profile_mark( profPrev );
}
