#ifndef SHADER_SHARED_H
#define SHADER_SHARED_H

#ifndef GLOBAL_SHADER_C
	#define GLSL
    #define USE_VK_PBR
    //#define USE_VK_IMGUI
#endif

#ifdef GLSL
    #define VK_DLIGHT_GPU

    #define M_PI 3.1415926535897932384626433832795
    #define M_HALF_PI 1.57079632679

    #if defined(USE_LIGHTMAP) || defined(USE_LIGHT_VECTOR) || defined(USE_LIGHT_VERTEX)
	    #define USE_LIGHT
    #endif

    #if defined(USE_LIGHT) && !defined(USE_FAST_LIGHT)
	    #define PER_PIXEL_LIGHTING 
    #endif
#endif

#if defined(USE_VBO_GHOUL2) || defined(USE_VBO_MDV)
	#define USE_VBO_MODEL
#endif

// descriptor idx
#define VK_DESC_STORAGE					0
#define VK_DESC_UNIFORM					0
#define VK_DESC_TEXTURE0				1
#define VK_DESC_TEXTURE1				2
#define VK_DESC_TEXTURE2				3
#define VK_DESC_FOG_COLLAPSE			4
#ifdef USE_VK_PBR
#define VK_DESC_PBR_BRDFLUT				5
#define VK_DESC_PBR_NORMAL				6
#define VK_DESC_PBR_PHYSICAL			7
#define VK_DESC_PBR_CUBEMAP				8
#define VK_DESC_PBR_DELUXE				9
#define VK_DESC_DEVO_MASK				10	// DevoJK: DevoGI lamp shadow masks of the lightmap
#define VK_DESC_DEVO_SSR_COLOR			11	// DevoJK: the finished screen-space reflections of the last frame
#define VK_DESC_DEVO_SSR_DEPTH			12	// DevoJK: the last frame's eye depth, for screen-space reflections
#define VK_DESC_DEVO_SSR_PICTURE		13	// DevoJK: glass's own ray-traced reflections: the rays' data and the last frame's picture
#define VK_DESC_COUNT					14
#else
#define VK_DESC_COUNT					5
#endif

#define VK_DESC_TEXTURE_BASE			VK_DESC_TEXTURE0
#define VK_DESC_FOG_ONLY				VK_DESC_TEXTURE1
#define VK_DESC_FOG_DLIGHT				VK_DESC_TEXTURE1

// uniform binding idx
#define VK_DESC_UNIFORM_MAIN_BINDING		0
#define VK_DESC_UNIFORM_CAMERA_BINDING		1
#define VK_DESC_UNIFORM_LIGHT_BINDING		2
#define VK_DESC_UNIFORM_ENTITY_BINDING		3
#define VK_DESC_UNIFORM_BONES_BINDING		4
#define VK_DESC_UNIFORM_FOGS_BINDING		5
#define VK_DESC_UNIFORM_GLOBAL_BINDING		6
#define VK_DESC_UNIFORM_COUNT				7	// dynamic uniform buffers in the set
// DevoGI: the sun's shadow map, a sampler in the same set (not a uniform buffer, so not counted)
#define VK_DESC_UNIFORM_DEVO_SHADOW_BINDING	7

#ifdef GLSL
    #ifdef USE_TX2
	    #define USE_TX1
    #endif

    #ifdef USE_CL2
	    #define USE_CL1
    #endif

    #define STRUCT(content, name) struct name { content };
    #define INT(n)		int n;
    #define UINT(n)		uint n;
    #define FLOAT(n)	float n;
    #define VEC2(n)		vec2 n;
    #define VEC3(n)		vec3 n;
    #define VEC4(n)		vec4 n;
    #define MAT4(n)		mat4 n;
    #define MAT4X3(n)	mat4x3 n;
    #define MAT3X4(n)	mat3x4 n;
    #define UVEC2(n)	uvec2 n;
    #define UVEC3(n)	uvec3 n;
    #define UVEC4(n)	uvec4 n;
	#define IVEC3(n)	ivec3 n;
	#define IVEC4(n)	ivec4 n;
    #define PAD1(n)
    #define PAD2(n)
    #define PAD3(n)
#else
    #define STRUCT(content, name) typedef struct { content } name;
    #define INT(n)		int32_t n;
    #define UINT(n)		unsigned int n;
    #define FLOAT(n)	float n;
    #define VEC2(n)		vec2_t n;
    #define VEC3(n)		vec3_t n;
    #define VEC4(n)		vec4_t n;
    #define MAT4(n)		mat4_t n;
    #define MAT3X4(n)	mat3x4_t n;
    #define UVEC2(n)	unsigned int n[2];
    #define UVEC3(n)	unsigned int n[3];
    #define UVEC4(n)	unsigned int n[4];
	#define IVEC3(n)	ivec3_t n;
	#define IVEC4(n)	ivec4_t n;
    #define PAD1(n)     int n;
    #define PAD2(n)     vec2_t n;
    #define PAD3(n)     vec3_t n;
#endif

// entity
STRUCT (  
    VEC4	( ambientLight )
    VEC4	( directedLight )
    VEC4	( localLightOrigin )
    VEC4	( localViewOrigin )
    MAT4	( modelMatrix )
, vkUniformEntity_t )

// non-vbo entity fallback
STRUCT(
    MAT4(modelMatrix)
, vkEntityMatrix_t)

// bones
STRUCT(
    MAT3X4( boneMatrices[72] )
, vkUniformBones_t)

// camera
// DevoJK: ssrPrevClip takes a point in the world to where it was on the last frame's
// screen (that frame's projection * view, y flipped as the pipelines draw it); ssrParams.x
// is 1 when this view may use screen-space reflections (the player's own view, with a
// last frame of the same map to look into), y = how strong they are
STRUCT(
    VEC4( viewOrigin )
    MAT4( ssrPrevClip )
    VEC4( ssrParams )
, vkUniformCamera_t)

// fog
#define FOG_ENTRY_T(n) vkUniformFogEntry_t n;

STRUCT (  
    VEC4	( plane )
    VEC4	( color )
    FLOAT	( depthToOpaque )
    INT 	( hasPlane )
    PAD2	( pad0 )
, vkUniformFogEntry_t )

STRUCT (  
	INT		        ( num_fogs )
    PAD3	        ( pad0 )
    FOG_ENTRY_T     ( fogs[16] )
, vkUniformFog_t )

#undef FOG_ENTRY_T

// surface sprites
STRUCT (  
    VEC2	( fxGrow )
    FLOAT	( fxDuration )
    FLOAT	( fadeStartDistance )
    FLOAT	( fadeEndDistance )
    FLOAT	( fadeScale )
    FLOAT	( wind )
    FLOAT	( windIdle )
    FLOAT	( fxAlphaStart )
    FLOAT	( fxAlphaEnd )
    PAD2	( pad0 )
, SurfaceSpriteBlock )

// global
STRUCT (  
    VEC4	( matrix )
    VEC4	( offTurb )
, vktcMod_t )

STRUCT (  
    VEC3	( vector0 )
    PAD1    ( pad0 )
    VEC3	( vector1 )
    INT	    ( type )
, vktcGen_t )

#if defined(PER_PIXEL_LIGHTING) || defined(USE_LIGHT_VECTOR) || defined(USE_VBO_MODEL) || defined(IS_REFRACTION_GLSL)
    #define TCMOD_T(n)          vktcMod_t n;
    #define TCGEN_T(n)          vktcGen_t n;
    #define BUMDLE_T(n)         vkBundle_t n;
    #define DISINTEGRATION_T(n) vkDisintegration_t n;
    #define DEFORM_T(n)         vkDeform_t n;

    STRUCT (  
        VEC4	( baseColor )
        VEC4	( vertColor )
        TCMOD_T	( tcMod )
        TCGEN_T	( tcGen )
        INT	    ( rgbGen )
        INT	    ( alphaGen )
        INT	    ( numTexMods )
        PAD1    ( pad0 )
    , vkBundle_t )

    STRUCT (  
        VEC3	( origin )
        FLOAT	( threshold )
    , vkDisintegration_t )

    STRUCT (  
	    FLOAT	( base )
	    FLOAT	( amplitude )
	    FLOAT	( phase )
	    FLOAT	( frequency )

	    VEC3	( vector )
	    FLOAT	( time )

	    INT		( type )
	    INT		( func )
        PAD2    ( pad0 )
    , vkDeform_t )

    STRUCT (  
        BUMDLE_T            ( bundle[3] )
        DISINTEGRATION_T    ( disintegration )
        DEFORM_T            ( deform )
        FLOAT               ( portalRange )
        PAD3                ( pad0 )
		VEC4				( specularScale )
		VEC4				( normalScale )
		// DevoJK: x = 1 for the map's own surfaces, which may use screen-space reflections
		// (the shader needs the spot in world space, which a moving model doesn't give)
		VEC4				( devoSSR )
    , vkUniformGlobal_t )

    #undef TCMOD_T
    #undef TCGEN_T
    #undef BUMDLE_T
    #undef DISINTEGRATION_T
    #undef DEFORM_T
#endif

// light
#ifdef VK_DLIGHT_GPU
    // DevoGI near-lamp shadows: how many lights near the player throw the shadows of
    // moving things at most (each needs up to 6 shadow-map tiles)
    #define DEVO_LAMP_SHADOW_MAX	4
    // tiled light culling: the view is split into this many tiles, and each tile lists
    // (as 128 bits) the lights that can reach any pixel in it (see R_DevoGI_TileLights)
    #define DEVO_TILE_COLS			32
    #define DEVO_TILE_ROWS			18
    // and split by distance from the camera into this many slices (4 per doubling of the
    // distance, from DEVO_SLICE_NEAR units on): a pixel looks only at the lights that reach
    // both its tile and its slice
    #define DEVO_SLICES				32
    #define DEVO_SLICE_NEAR			16.0
    #define DEVO_SLICES_PER_OCTAVE	4.0
    // the baked lamp shadow masks: up to this many RGBA layers of four channels each
    // (channel 3 holds the contact shadows), see dgLiveLighting::lampMask
    #define DEVO_MASK_LAYERS_MAX	4
    #define DEVO_MASK_CHANNELS		16
    #define LIGHT_ENTRY_T(n) vkUniformLightEntry_t n;

    // origin.w is the light type: 0 = the game's dynamic lights (q3 falloff),
    // 1 = a DevoGI glowing lamp surface (faces normal.xyz), 2 = a DevoGI lamp that
    // shines everywhere; 4 and 5 are the same for coloured lamps, which high spec draws
    // live in full instead of baking them. For DevoGI lamps normal.w softens the light
    // right at the lamp (its area), and the light fades out smoothly before radius.
    // origin.w carries more, packed as type + 10 * ( mask channel + 1 ) +
    // 1000 * ( shadow slot + 1 ): the lamp's channel in the baked lamp shadow masks and
    // its near-lamp shadow slot (devo_lamp_shadow), each 0 when it has none.
    STRUCT (  
	    VEC4				( origin )
	    VEC3				( color )
	    FLOAT				( radius )
	    VEC4				( normal )
	    VEC4				( axis )	// a glowing rectangle: xyz its first edge times half its length, w half its width (0: a point)
    , vkUniformLightEntry_t )

    // devo_sun_dir.w = 1 when DevoGI real-time lighting is on (r_devoGI_live):
    // lightmaps then hold bounce light only, with the sun's baked shadow in alpha
    STRUCT (  
	    UINT				( num_lights )
	    // devo_mask_layers: how many layers the lamp masks have (2 to DEVO_MASK_LAYERS_MAX);
	    // devo_mask_bands: how many bands the lamp mask image has - the masks' layers, then
	    // the low spec light directions when there are any
	    FLOAT				( devo_mask_layers )
	    FLOAT				( devo_blend_r1 )	// (unused)
	    FLOAT				( devo_mask_bands )
	    VEC4				( devo_sun_dir )
	    VEC4				( devo_sun_color )	// rgb: the sun; w: GPU light per lightmap step (for the highlight shoulder)
	    // DevoGI sun shadow maps (two cascades side by side in one image):
	    // world -> each cascade's clip space; params: x = 1 when valid,
	    // y = one texel across the whole image (u), z = one texel (v), w = fade start;
	    // offset: how far to push each cascade's lookups off the surface (x near, y far),
	    // z = the final overbright scale (where on-screen white is), w = 1 when lamps are baked
	    MAT4				( devo_shadow_mvp0 )
	    MAT4				( devo_shadow_mvp1 )
	    VEC4				( devo_shadow_params )
	    VEC4				( devo_shadow_offset )
	    // DevoGI near-lamp shadows: lights right by the player throw the shadows of
	    // everything that moves (players, weapons, doors). Each such light has up to six
	    // views, one per side of a cube around it, drawn into tiles below the sun's
	    // cascades. A light entry finds its slot in origin.w (see the light list).
	    // params: x = lights with shadows, y = a tile's width and z = its height in
	    // the image (0..1), w = tiles per row; lamp[k] = tile of each cube side
	    // (+X -X +Y -Y, then +Z -Z, -1 = nothing there) and how far to push lookups off
	    // the surface per unit of distance (z); mvp: world -> each tile's clip space
	    VEC4				( devo_lamp_shadow_params )
	    VEC4				( devo_lamp_shadow[DEVO_LAMP_SHADOW_MAX * 2] )
	    MAT4				( devo_lamp_shadow_mvp[DEVO_LAMP_SHADOW_MAX * 6] )
	    // tiled light culling: rect = the view in render pixels (x, y, width, height;
	    // width 0 = no tiles, every light everywhere); the masks follow the light list -
	    // only a view that uses them uploads them (see vk_update_light_constants)
	    VEC4				( devo_tile_rect )
	    // x: how many lights at the start of the list a low spec pixel looks at (the game's
	    // own lights and the light sources throwing a character's shadow come first);
	    // y: how many of them are the game's own lights (sabers, shots) - all that high
	    // spec beyond r_devoGI_blendRadius looks at: out there everything else is baked
	    VEC4				( devo_far )
	    VEC4				( devo_view_fwd )	// the view's forward axis (xyz) and the camera's distance along it (w), for the slices
	    // the lights of each baked mask channel, and [DEVO_MASK_CHANNELS] the ones drawn
	    // regardless of the masks (the game's own lights, lamps without a channel, near-lamp shadows)
	    UVEC4				( devo_chan_mask[DEVO_MASK_CHANNELS + 1] )
	    LIGHT_ENTRY_T		( light[128] )
	    UVEC4				( devo_tile_mask[DEVO_TILE_COLS * DEVO_TILE_ROWS] )	// (128: every coloured lamp in view fits, see R_DevoGI_FillLights)
	    UVEC4				( devo_slice_mask[DEVO_SLICES] )	// the lights reaching each distance slice
    , vkUniformLight_t )

    #undef LIGHT_ENTRY_T
#else
    STRUCT (  
	    VEC4				( item )
    , vkUniformLight_t )
#endif


// depth extract
// ~sunny, implement z-prepass later. see issue: #68
STRUCT (
	VEC4	( projection )
    VEC2    ( inv_size )
    VEC2    ( pad0 )
, vkExtractDepth_t )

// SSAO
STRUCT (
	VEC4	( projection )

    VEC2    ( texture_scale )   // aka pad0
    FLOAT   ( frame_noise )
	FLOAT	( radius )

	FLOAT	( bias )
	FLOAT	( intensity )
	FLOAT	( power )
	FLOAT	( samples )

	FLOAT	( reverse_depth )
	FLOAT	( inv_width )
	FLOAT	( inv_height )
	FLOAT	( depth_falloff )

	UINT	( mode )
	UINT	( slices )
	UINT	( steps )
, vkExtractSSAO_t )

STRUCT (  
    VEC4	( projection )

    VEC2    ( texture_scale )   // aka pad0
    FLOAT	( depth_radius )
    FLOAT	( depth_sharpness )

    FLOAT	( inv_width )
    FLOAT	( inv_height )
, vkBlurSSAO_t )

/*
Motion blur (one push block for all its passes):
prev_x/y/w - rows x, y and w of the matrix from this frame's eye space to the previous
             frame's clip space (projection of the previous frame times its view times the
             inverse of this frame's view)
eye        - x: ax, y: cx, z: ay (eye position from a pixel and its depth),
             w: number of moving-model spheres in the motion blur buffer
strength   - x: camera, y: other characters' own motion, z: the player's own model
params     - x: unused, y: blur scale (fraction of the frame's motion), z: tile size in
             pixels, w: gather samples
eye.x = d * ( ax * ndc.x ) + cx,  eye.y = d * ay * ndc.y,  eye.z = -d
*/
STRUCT (
	VEC4	( prev_x )
	VEC4	( prev_y )
	VEC4	( prev_w )
	VEC4	( eye )
	VEC4	( strength )
	VEC4	( params )
, vkMotionBlur_t )

/*
DevoJK screen-space reflections (one push block for all their passes):
eye        - x: ax, y: cx, z: ay (eye position from a pixel and its depth, as in the motion
             blur above), w: where the half-size picture ends in the shrunk picture's image
params     - xy: the blur's step between samples, in half-size pixels; z: shifts where the
             rays' steps start, different every frame; w: how much of this frame goes into
             the blend with the frames before (1 = all of it)
prev_x/y/w - as in the motion blur: from this frame's eye space to the last frame's screen
up         - xyz: the world's up direction in eye space; w: not used
*/

// The traced and the half blurred image carry a second number in their alpha: how far the
// reflected thing lies behind the mirror, seen from the eye (0 = right at the surface, 1 =
// far), in 16 steps. The blur needs it - see ssr_blur.frag. Sharp ones get the small
// numbers, where a 16-bit float is finest.
#define DEVO_SSR_PACK( trust, far )	( floor( clamp( far, 0.0, 1.0 ) * 15.0 + 0.5 ) * 2.0 + clamp( trust, 0.0, 1.0 ) )
#define DEVO_SSR_FAR( a )			( floor( ( a ) * 0.5 ) / 15.0 )
#define DEVO_SSR_TRUST( a )			( ( a ) - floor( ( a ) * 0.5 ) * 2.0 )
STRUCT (
	VEC4	( eye )
	VEC4	( params )
	VEC4	( prev_x )
	VEC4	( prev_y )
	VEC4	( prev_w )
	VEC4	( up )
, vkSSR_t )

// moving-model spheres per frame in the motion blur buffer: eye-space centre and radius,
// then eye-space motion since the previous frame (w: 1 = the player's own model)
#define MB_MAX_SPHERES 64

// lightgrid
#define LIGHTGRID_DEBUG_MODE_DISABLED   0
#define LIGHTGRID_DEBUG_MODE_AMBIENT    1
#define LIGHTGRID_DEBUG_MODE_DIRECTED   2
#define LIGHTGRID_DEBUG_MODE_DIRECTION  3
#define LIGHTGRID_DEBUG_MODE_COUNT      4

STRUCT (  
    VEC4	( ambientLight )
    VEC4	( directedLight )
    VEC4	( lightDir )
, vkLightGridSample_t )
#endif