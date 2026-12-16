# DevoJK
DevoJK is a Jedi Knight: Jedi Academy multiplayer client by **Devoted**. It's built on [JKSunny's EternalJK](https://github.com/JKSunny/EternalJK) with the Vulkan PBR renderer, which itself builds on [EternalJK](https://github.com/eternalcodes/EternalJK), [jaPRO](https://github.com/videoP/jaPRO) and [OpenJK](https://github.com/JACoders/OpenJK).

Its heart is **DevoGI**, a new ray-traced lighting system.

> **Which bake?** If your disk space and time allow it, **EQ bake** your maps with the **Precompile Shaders** tool in the game folder (hours per map, 0.5 to 2 GB per file). If not, just play: the game bakes each map at **normal quality** on its first load. **Never play on a Fast bake:** it is for testing only and looks very bad. See [Which bake should I use?](MANUAL.md#which-bake-should-i-use)

> **Status:** 0.1.57. Things may still change; feedback is very welcome under [issues](https://github.com/Dadunito/DevoJK/issues).

## What's new in 0.1.57
* **Renders** (`fullrender`): a console command that saves one picture at the highest quality the renderer can make, whatever your settings say, and puts everything back afterwards. Your config is never changed.
  * `fullrender image` saves the current view as `screenshots/render_<date>.jpg`.
  * `fullrender spots x y z yaw [x y z yaw ...]` does the same at up to 32 places in one go (as `setviewpos` takes them; needs `devmap`), as `render_<date>_spot1.jpg`, `_spot2` and so on.
  * The picture is drawn at the window's full size whatever the resolution scale, with the most anti-aliasing the card has. Anti-aliasing and the bigger shadow maps share a budget of a fifth of the graphics memory, so integrated graphics don't run out (on an integrated AMD Radeon: 1920x1080, 8x, sun shadows 8192, near-light shadows 1024).
  * Sun shadows at their sharpest with the far range on, all four near-light shadows, ray-traced reflections at one ray per pixel with four times the reach and the least blur, the sharpest texture filtering, motion blur with 64 samples and a light ambient occlusion (GTAO).
  * It takes two video restarts, one in and one out. The game stands still for a few seconds per picture, longer on weak cards.
* **Reflections are calmer:**
  * Every reflection is a fifth fainter, rays and cubemaps alike. Only their strength changed, not their sharpness or what they show; glass keeps its own.
  * Ray-traced reflections a further 15% fainter: they are more exact than the cubemaps, and at the same strength they made floors look freshly waxed.
  * Ray-traced reflections fade with depth: the further the reflected thing lies behind the mirror, the fainter it gets, down to a little over half. Whatever stands on the floor still reflects fully at its foot. No extra cost.
* **Reflections belong to the material**, not to a pane of glass over it. Most visible on maps with a PBR texture pack, whose textures bring normal, height, roughness and AO maps:
  * **They bend with the normal map:** each reflection pixel looks where the bumped surface points, not the flat one, so reflections ripple over grooves, plates and planks, and bevelled edges catch thin lines of light.
  * **Rough spots blur them:** the blur width follows each pixel's roughness (8 samples on two rings, from about a pixel on polished spots to several on worn ones), so worn patches look matte instead of only dimmer.
  * **Hollows and shadow hide them:** the material's AO map (as specular occlusion), the height map's dents (down to a quarter in the deepest), the baked shadows of corners and contact and the shadows of players now darken ray-traced reflections too, not only the cubemap.
  * All of it a third stronger than the plain formulas (`DEVO_MATERIAL_STRENGTH` 1.3), for the cubemap as well.
  * **With ray-traced reflections off**, the cubemap is 30% stronger, so surfaces reflect about as much as with the rays. With rays on it only fills in where they find nothing, unchanged.
  * A few extra texture reads per shiny pixel, no extra rays.
* **Dynamic glow reaches a little less far**, at the same strength: of its four blur sizes the widest counts a quarter less and the narrower ones a little more.
* No rebake needed: bakes from 0.1.56 (v56) are used as they are.
* **Which bake to use, made clearer** in the manual, here and in Precompile Shaders: EQ bake if disk space and time allow it, otherwise the game's own normal bake. Fast bake is for testing only and looks very bad.

![](docs/gallery/v0157_01.jpg)

![](docs/gallery/v0157_02.jpg)

## 0.1.56
* **Ray-traced reflections** (`r_devoRT`, on by default): shiny floors, walls and glass now reflect the map itself instead of only what is on screen.
  * At map load the world's triangles go into a bounding volume tree (duel2: 34,000 triangles, 23,000 boxes, built in 26 ms) that lives in one storage buffer on the graphics card. Every reflection pixel follows its ray through that tree, so reflections carry on past the screen's edges and show what is behind the camera too.
  * Where the hit was visible in the last frame (its depth matches), the colour is taken from the picture itself; elsewhere from the hit triangle's texture (its average colour), lit by the baked DevoGI light (the full bake pages at half size) plus its glow. Where a ray hits nothing, the map's cubemap fills in.
  * Players and NPCs are in the rays as simple capsules of their size and lit colour (up to 32 per frame).
  * The result is blurred by the surface's roughness and by how far the reflected object is behind the mirror, and blended over frames to keep it steady.
  * **Reflection quality** (`r_devoRTQuality`, 0.25 to 1, default 0.5): the share of the screen's size each way that gets its own ray. Higher is sharper, lower is softer and faster. Measured on an integrated AMD Radeon on duel2 at quality 0.5: about 2.5 ms at 960x540, 7.6 ms at 1920x1080.
  * Test views for checking a map: `r_devoRTView 1` how far each ray went, `2` how much work it was, `3` what each ray sees.
* **Screen-space reflections and the live cubemap are gone:** the rays replace both. With rays off, every shiny surface uses the map's baked cubemaps.
* **Glass:**
  * Found by how its shader is written: a blended `tcGen environment` stage, a surface marked as glass with a mostly see-through picture, or a see-through filter and add pair (duel_sundari's windows). Its painted-on fake reflection is replaced by the real one; tint, frost and wire mesh stay.
  * Glass isn't in the depth image the reflection pass works from, so it shoots its own ray for every pixel while it is drawn. With rays off it uses the same cubemap as everything else.
  * Clear glass always keeps a thin, cool grey body under its reflection, a little thicker at grazing angles, so a pane never vanishes when it is looked at straight on.
  * See-through windows that aren't marked as glass (duel_rishi2) keep their tint and lose only their fixed streak picture.
* **Bake (bake version 56, rebake needed):**
  * **Glow masks light the map:** glowing parts of a texture (door lights, status panels) now give light from where they actually glow, in their own colour and size, faint ones included. `oneshotanimMap` stages are read too. A budget of 1000 spots per map merges small dots of one colour in one plane, so busy maps stay manageable (vjun3: 2166 lights).
  * **Coloured light balance:** a coloured lamp is turned down where much light of the same hue already comes together and turned up where it is alone, between 0.15x and 1.6x. Red used to flood some rooms (duel4) and be missing in others (duel2), because the old calibration only looked at brightness, and red has little of it.
  * **Contact shadows:** reach 56 to 30 units, 20% softer, 48 rays instead of 24, smoothed over neighbouring texels. Fine corners are cleaner and less grainy.
  * Each bounce now uses its own random numbers.
* **Bakes over 2 GB load:** big bakes (mp/ffa5 at high detail is 2.2 GB) were seen as missing and baked again at every start, because the engine's file functions hold sizes in 32 bits. They are now read and written directly, and saved to a `.part` file that is swapped in when complete. Bakes over 2 GB must stay loose files, not in a pk3.
* **Shader files missing their last `}`** are read the way the original game reads them, with the brace added, instead of being dropped (Tokyo lost its sky and its sky light). The game and the bake tool do the same.
* **New defaults**, the settings DevoJK is tuned with: High spec performance mode (`r_devoGI_live 1`), motion blur on (`r_motionBlur 1`, longest blur 32), SFX saber trail (`cg_saberTrail 3`, length 1.68, glow width 0.525, glow strength 0.58), dynamic glow 0.4, highlight roll-off off (`r_devoToneKnee 1`), no blob shadows under players (`cg_shadows 0`, DevoGI draws real ones), ragdoll deaths (`broadsword 1`). Settings already in your config stay as they are.
* **EQ bakes recommended:** the game bakes at standard quality. For the best lighting, bake your maps with **EQ bake** in **Precompile Shaders**; it takes hours per map.
* **Live sun shadows** reach 35% further: `r_devoGI_sunShadowRange` 1024 -> 1382.
* **Menus:** DevoJK's own settings are on the DJK pages only. Global Illumination and Motion Blur are no longer doubled in the normal video menus. Ray-traced reflections and Reflection quality are on the DevoGI page.
* Bakes from 0.1.55 (v55) are rebuilt on first load, or prebake them with **Precompile Shaders**.

![](docs/gallery/v0156_01.jpg)

| | |
|---|---|
| ![](docs/gallery/v0156_02.jpg) | ![](docs/gallery/v0156_03.jpg) |
| ![](docs/gallery/v0156_04.jpg) | ![](docs/gallery/v0156_05.jpg) |

![](docs/gallery/v0156_06.jpg)

## 0.1.55
* **Float colour buffer** (`r_hdr 1`): `R16G16B16A16_SFLOAT` instead of `R16G16B16A16_UNORM`, which clipped everything above 2x white. Light above white now survives to the final pass; the per-surface roll-off at 80% of white in the fragment shader is gone. Screenshots go through the final pass like the screen (gamma, overbright, roll-off) and half floats are decoded on the CPU where the GPU can't blit.
* **Highlight roll-off** (`r_devoToneKnee`, default 0.9): one curve at the end of `gamma.frag` on the brightest channel, all channels scaled together: unchanged up to the knee, then an exponential shoulder towards 97% of white, so sunlit walls keep their texture instead of clipping flat. 1 = off.
* **Bloom:**
  * Blended as "screen" (`1 - (1 - a)(1 - b)`, dual-source blending in `bloom_screen.frag`; plain additive where the GPU lacks it), so the glow can never push anything past white.
  * Bloom buffers are half float with the float colour buffer, so the glow carries the real over-white brightness. It keeps its source's hue (saturation x1.35), the fine blur levels weigh most (1.6 / 1.0 / 0.6 / 0.35) and it is capped at 0.95 of white.
  * `r_bloom_intensity` default 0.06 (menu 0.01 to 0.25). Strength, threshold and extraction mode rebuild the post-process pipelines on change: live, no `vid_restart`.
  * New extraction mode `r_bloom_threshold_mode 3`: only the light above the threshold blooms, with a soft knee.
* **Dynamic glow fix:** a glow stage merged into the stage before it (the usual JA lamp: lightmap, texture, added glow) keeps glowing; the glow pass draws only its glow layer and no per-pixel lighting. Glow strength now scales from 0 with `r_DynamicGlowIntensity` (it was the value minus 1, so the default 0.8 gave no glow at all).
* **Bake (bake version 55, rebake needed):**
  * **Light floor:** worldspawn's `_minlight` is honoured as a soft fill of 0.7x its value where DevoGI's own light is 0, fading out (`floor * exp(-lit / floor)`) as the light grows. Corridors no lamp reaches are dim instead of black (28 original maps have a `_minlight`).
  * **Light guesser** (`r_devoGI_guessLights`, default 1 in the game, off in Precompile unless **Guess missing lights** is ticked; `mapcompiler -guesslights`): where an old map relit by DevoGI comes out clearly darker than its original lightmaps (below 70% and at least 12 levels darker), because the original compile removed its light entities, the lamps are found where the grid's light directions cross, and at most 64 dim, very soft filler lights are added, 1 or 2 per room, never in the sun or under the sky. The exposure match is unchanged.
  * **Island padding:** lightmap islands are padded by copying the nearest edge texel outwards over 8 passes (straight neighbours before diagonals) instead of averaging, like texture painters do it.
  * **Wall-foot leaks:** downsampled bounce and light-direction maps average only real texels; surfaces packed tight against another one move to a padded spot of their own; buried texels take their light from the nearest neighbour with a clear line of sight; texels hidden behind walls keep no more light than the room side; contact shadows padded within +-2 texels.
  * **Stable calibration:** lamp calibration samples are picked by a hash of world position instead of the texel index, so moving surfaces in the atlas no longer changes the brightness.
* **Live sun shadows:** sharp range `r_devoGI_sunShadowRange` 768 -> 1024. The coarse second cascade is off by default (`r_devoGI_sunShadowFar 0`, one sun view less per frame): beyond the sharp range the baked sun shadow takes over. **Distant live sun shadows** in both DJK menus turns it back on.
* **Menus:** **Global Illumination** on/off in Setup → Video (main menu) and Setup → Lighting (in-game menu); **Motion Blur** on/off in Setup → More Video (main menu) and Setup → Video (in-game menu), since it works with DevoGI off too. Bloom strength and highlight roll-off sliders on the DJK Vulkan page.
* Bakes from 0.1.54 (v53) are rebuilt on first load, or prebake them with **Precompile Shaders**.

| | |
|---|---|
| ![](docs/gallery/v0155_01.jpg) | ![](docs/gallery/v0155_02.jpg) |
| ![](docs/gallery/v0155_03.jpg) | ![](docs/gallery/v0155_04.jpg) |

## 0.1.54
* **Motion blur** (`r_motionBlur`): per-pixel reconstruction filter after McGuire et al., "A Reconstruction Filter for Plausible Motion Blur" (I3D 2012), as five full-screen passes between the world and the HUD:
  * **Velocity:** each pixel's eye position is reconstructed from linear depth and reprojected with the previous frame's view-projection, giving the camera's share of the screen-space motion. Up to 32 moving ghoul2 models (players and NPCs, matched across frames by model instance) are passed as body and leg spheres with their own eye-space motion in a per-frame storage buffer; pixels inside a sphere are reprojected from the model's previous position, giving the model's share.
  * **Separate strengths:** camera (`r_motionBlurCamera`, default 0.5), other characters (`r_motionBlurCharacters`, default 3) and the player's own model in third person (`r_motionBlurPlayer`, default 0.1). The own model is tracked from frame to frame by distance and direction to the camera, so fast camera swings around it leave it sharp.
  * **Tile max and neighbour max:** the longest motion per tile and across its 3x3 neighbourhood bound the gather radius (`r_motionBlurRadius` pixels at 1080p, scaled with the resolution).
  * **Gather:** `r_motionBlurSamples` jittered samples along the dominant motion, weighted by soft depth comparison and by cone and cylinder coverage of each sample's own motion, so foreground objects keep sharp silhouettes against blurred backgrounds and vice versa.
  * **Frame-rate independent:** blur length is the motion during `r_motionBlurShutter` milliseconds. The first-person weapon stays sharp; the sky blurs only with camera rotation; camera cuts, teleports and map changes reset the history.
* **Menu:** motion blur, its three strengths and the longest blur length under Setup → DJK Settings → DevoGI, in the main and the in-game menu.
* No rebake needed: 0.1.53 bakes (v53) load as they are.

| | |
|---|---|
| ![](docs/gallery/v0154_01.jpg) | ![](docs/gallery/v0154_02.jpg) |
| ![](docs/gallery/v0154_03.jpg) | ![](docs/gallery/v0154_04.jpg) |

![](docs/gallery/v0154_05.jpg)

## 0.1.53
* **Per-light occlusion masks:** every light source gets a baked mask channel (up to 15 channels in up to 4 RGBA mask layers, channels assigned by DSATUR graph colouring); live lighting is clipped to the baked visibility, so no light leaks through walls and no popping across rooms. Each texel keeps the masks of its 8 strongest light sources, with a smoothstep handover against the 9th to avoid seams in specular highlights.
* **High spec bake:** coloured light sources and fire baked with live specular on top; bounce light saturation matched to low spec; the high spec bake stores its own dominant light directions (LDIR) and no longer depends on the low spec bake.
* **Low spec bake:** same bounce light, contact AO, exposure and tone mapping as high spec, with all light sources baked in; per-texel dominant light direction stored, so normal and height maps are shaded along it (relief and highlights without live lights); real-time character shadows from nearby light sources.
* **Clustered light culling:** screen tiles split into 32 depth slices, lights listed per cluster only within their effective reach (attenuated contribution > 0.001); per-pixel light loop walks only the mask channels that light it, with mask rejection before any shading work and a back-facing early-out. Mask reads via selects keep them in registers (about 10 ms less per frame at 1080p on an integrated GPU).
* **Depth pre-pass** for opaque world geometry (`r_devoDepthPrepass`) and **depth-only shadow map passes** (`r_devoShadowDepthOnly`).
* **Light attenuation:** smooth falloff from 0.001 to 0.0005 at the end of a light's reach instead of a hard cutoff; tile culling radius matched.
* **Area lights:** rectangle lights blend from the exact form factor to the point approximation between 3x and 4x their size, using the direction to the nearest point on the rectangle (no circular discontinuity in highlights and reflections).
* **Cubemap assignment:** patches, triangle soups and map models inherit the cubemap of the adjacent surfaces they touch and face; faces shaded as one smooth surface share one probe (no hard reflection seams on curved geometry).
* **Flares:** visibility test tolerates 24 units of depth behind the flare origin, as in the original renderer (no flicker when approaching).
* **GPU profiler:** `r_devoProfile 1` draws per-stage GPU timings (timestamp queries: sun shadows, light shadows, depth pre-pass, main view, glow, bloom and post), averaged over 0.5 s. `r_devoGI_tileStats` reports light counts per cluster.
* **Bake format v53:** maps baked with 0.1.2 (v51) are rebuilt on load.

| | |
|---|---|
| ![](docs/gallery/v0153_01.jpg) | ![](docs/gallery/v0153_02.jpg) |
| ![](docs/gallery/v0153_03.jpg) | ![](docs/gallery/v0153_04.jpg) |
| ![](docs/gallery/v0153_05.jpg) | ![](docs/gallery/v0153_06.jpg) |

## 0.1.2
* **Dirt mapping:** baked contact AO (stored in the lamp masks' alpha channel) for tight corners and ledges, plus large-scale AO with a wider radius and a softer falloff.
* **Cubemap reflections:** per-floor cubemap probes replace the legacy `tcGen environment` shine stages; glass, metals and polished floors reflect the room, with specular occlusion from baked and live shadows.
* **PBR pipeline:** `.mtr` materials (roughness/metalness, normal and height maps) feed both the bake and the live shading; normal maps shape the baked lightmaps, parallax only for real height maps.
* **Sky box sun extraction:** maps without a `q3map_sun` get a sun direction and colour detected from the sky box textures.
* **Cascaded live sun shadows:** two cascades with full-map shadow views (fixes ffa5's sun camera), and `misc_model_static` geometry casts even outside the player's view frustum.
* **Low spec character shadows:** soft real-time shadow maps from the sun and nearby light sources over the fully baked lightmaps.
* **Bake pipeline:** separate high/low spec caches (`<map>_HI_GI.DAT`, `<map>_LO_GI.DAT`), Fast and EQ bake quality, texture-pack hashing with a rebake prompt, levelshot loading screen; the Bake tool keeps the system awake and can suspend it when done (30-second cancellable countdown).
* **New defaults:** cube mapping, bloom and dynamic glow on, 32-bit textures, full LOD and curve tessellation, 4x MSAA, 8x anisotropic filtering.

| | |
|---|---|
| ![](docs/gallery/v012_01.jpg) | ![](docs/gallery/v012_02.jpg) |
| ![](docs/gallery/v012_03.jpg) | ![](docs/gallery/v012_04.jpg) |
| ![](docs/gallery/v012_05.jpg) | ![](docs/gallery/v012_06.jpg) |
| ![](docs/gallery/v012_07.jpg) | ![](docs/gallery/v012_08.jpg) |
| ![](docs/gallery/v012_09.jpg) | ![](docs/gallery/v012_10.jpg) |
| ![](docs/gallery/v012_11.jpg) | ![](docs/gallery/v012_12.jpg) |
| ![](docs/gallery/v012_13.jpg) | ![](docs/gallery/v012_14.jpg) |
| ![](docs/gallery/v012_15.jpg) | ![](docs/gallery/v012_16.jpg) |
| ![](docs/gallery/v012_17.jpg) | ![](docs/gallery/v012_18.jpg) |

## Gallery
Ffa3, both performance modes in a visual comparison. **Low spec** GI is fully baked, and heavily optimized for lower spec machines, **high spec** adds the live sun and dynamic lighting with real-time shadows, prebaked Global Illumination style.

![Low spec and high spec, the hangar](docs/gallery/compare_1.jpg)
![Low spec and high spec, a corridor](docs/gallery/compare_2.jpg)
![Low spec and high spec, an archway](docs/gallery/compare_3.jpg)
![Low spec and high spec, a tower room](docs/gallery/compare_4.jpg)
![Low spec and high spec, the ship hangar](docs/gallery/compare_5.jpg)
![Low spec and high spec, the cantina](docs/gallery/compare_6.jpg)
![Low spec and high spec, a balcony](docs/gallery/compare_7.jpg)
![Low spec and high spec, the courtyard](docs/gallery/compare_8.jpg)

### Live shadows up close
| | |
|---|---|
| ![Complex shadows smoothly projecting onto the character](docs/gallery/feature_1.jpg) | ![Dynamic lights cast shadows](docs/gallery/feature_2.jpg) |
| Complex shadows fall smoothly across the character | Lights near you cast the shadows of everything that moves |
| ![More dynamic light shadows](docs/gallery/feature_3.jpg) | ![Smooth shadows, uniform regardless of what is above](docs/gallery/feature_4.jpg) |
| Every nearby light source, not just the sun | Smooth, even shadows, whatever hangs above |

## Features
* **Fully baked global illumination for every PC.** Low spec mode bakes everything: bounced light, soft shadows, darker corners, colour carried from wall to wall. In game it costs nothing more than the original lighting. Baking a map takes a while the first time, about 5 to 8 minutes for a map like ffa3 and longer for big indoor maps. Sorry about that! We're working on making it much faster. Once a map is baked, it's baked for good, and the wait is worth it.
* **High spec mode: baked and live, in levels of detail.** The sun is drawn live with real-time shadows. Light sources switch smoothly with distance: far away they're baked, in view they shine live over their baked shadows, and right next to you they cast real-time shadows of players, weapons and anything else that moves. The handover is designed to be invisible to the naked eye, while the expensive work only happens where you can see it.
* **The original lighting is never touched.** DevoGI swaps out a map's whole lighting without destroying anything: the classic lightmaps stay in the map as they were. To go back, just turn DevoGI off.
* **Rend2 maps keep their own lighting.** Maps made for rend2 bring HDR lightmaps and light grids (`*.hdr`, `*.raw`). DevoGI recognises them and switches itself off, and the Precompile tool marks them as not recommended to bake.
* **Drag-and-drop realism.** The ray tracer reads a map's lights however the mapper made them: light entities, shaders with surface lights, glowing textures, the sun and the sky. Nobody has to change their workflow, so every standard map is relit automatically, and that is the part we're proudest of.
* **Precompile Shaders.** A little tool in the game folder that bakes the lighting for as many maps as you like, outside the game. Let it run while you use your PC for something else, or while you build your own maps.
* **Full integration into Q3Map2.** [DevoQ3Map2](https://github.com/Dadunito/DevoQ3Map2) has the same baker built in: `mapcompiler -devogi`. Mappers can ship the baked lighting inside their pk3, and players get it with no wait. Mappers are very welcome!
* **SFX sabers, fixed and back.** The SFX saber system is reintegrated and fixed: the trail only shows while swinging, it has a length setting, black blades keep their colour, and the menus preview the SFX blade too.
* **DevoJK settings menu.** Setup → DevoJK, with a Vulkan page and a DevoGI page. The main switch is **Performance mode**: Low spec or High spec.

Everything about the settings, baking and recommended values is in the **[manual](MANUAL.md)**.

## Credits
DevoJK only exists thanks to the people who brought Vulkan and incredible graphics to Jedi Knight, and everyone who kept the game alive before them. Thank you to:
* **[JKSunny](https://github.com/JKSunny)**, for the Vulkan renderer, PBR and many graphics improvements in EternalJK. DevoJK is built directly on this work.
* **[ec-](https://github.com/ec-) and the [Quake3e](https://github.com/ec-/Quake3e) contributors**, whose Vulkan renderer the EternalJK one is based on, along with [kennyalive's Quake-III-Arena-Kenny-Edition](https://github.com/kennyalive/Quake-III-Arena-Kenny-Edition) and [suijingfeng's vkQuake3](https://github.com/suijingfeng/vkQuake3), which started it.
* **[eternal](https://github.com/eternalcodes)**, for creating and maintaining EternalJK, and **[bucky](https://github.com/Bucky21659)** for contributing to it.
* **[loda](https://github.com/videoP)**, for jaPRO and the client-side features EternalJK is built around.
* **The [OpenJK](https://github.com/JACoders/OpenJK) team** (JACoders), including ensiform, Razish, xycaleth, eezstreet, mrwonko and many more, for years of engine fixes and improvements.
* **anti2**, for the [Jedi Academy PBR Retexture](https://jkhub.org/files/file/4240-jedi-academy-pbr-retexture/), the recommended texture pack for DevoJK.
* **redsaurus and [JKEnhanced](https://github.com/JKEnhanced/OpenJK)**, for SFX sabers.
* **The [q3map2](https://github.com/isRyven/map-compiler) authors**, id Software, ydnar, the NetRadiant team, Aciz and ryven, whose compiler DevoQ3Map2 builds on.
* **Raven Software and Activision**, for making Jedi Academy and releasing its source code.

## For players
1. Download the latest release, or build DevoJK yourself (see below).
2. Copy the files into your Jedi Academy `GameData` folder. For Steam, that's `<Steam Folder>/steamapps/common/Jedi Academy/GameData/`.
3. Run `eternaljk.x86_64.exe`. The Vulkan renderer is selected with `cl_renderer rd-vulkan`.
4. Go to Setup → DevoJK and pick your **Performance mode**. The [manual](MANUAL.md) explains the rest.
5. **Bake your maps.** Best: run **Precompile Shaders** in the game folder, tick your maps and press **EQ bake**, if you have the disk space and time (hours per map, leave it overnight). Otherwise just play: the game bakes each map at normal quality the first time it loads. **Don't use Fast bake** to play: it is for testing only and looks very bad.

### Recommended: Jedi Academy PBR Retexture by anti2
[Jedi Academy PBR Retexture](https://jkhub.org/files/file/4240-jedi-academy-pbr-retexture/) by **anti2** is the recommended texture pack for DevoJK. It gives most single-player and many multiplayer textures and models PBR materials (`.mtr`: base colour, roughness/metalness, normal and height maps), which DevoJK's live shading and the DevoGI bake both use. They are drawn by DevoJK's renderer, which improves on the Vulkan renderer [JKSunny](https://github.com/JKSunny/EternalJK) created.
* **Download:** from [its JKHub page](https://jkhub.org/files/file/4240-jedi-academy-pbr-retexture/), or the `assets8_pbr*.pk3` files of the separate **PBR Retexture add-on** on the [releases page](https://github.com/Dadunito/DevoJK/releases). The add-on is version 0.8 of the pack, unchanged, only split into files under 2 GB for GitHub.
* **Install:** put all `assets8_pbr*.pk3` files in `GameData/base`.
* Its base colour textures replace the default ones and are made for PBR renderers: with the old renderer (`rd-eternaljk`) the game looks flat.
* Used under its author's terms: free to use as is in non-commercial projects. Fixes to its shaders or textures go back to anti2, to keep the pack up to date. Please rate and comment on the JKHub page.

## For developers
### Building
DevoJK uses CMake. On Windows with Visual Studio:
```
cmake -S . -B build -A x64
cmake --build build --config Release
cmake --install build --config Release --prefix <install folder>
```
The install folder gets the client, both renderers (`rd-vulkan` and `rd-eternaljk`) and the `EternalJK` folder with the game modules and assets. The Precompile tool and `mapcompiler.exe` come from [DevoQ3Map2](https://github.com/Dadunito/DevoQ3Map2).

### Where things are
* `codemp/rd-vulkan/devogi_core.cpp`: the baker. It's shared word for word with DevoQ3Map2, so the game and the compiler always bake the same lighting.
* `codemp/rd-vulkan/tr_devogi.cpp`: how the renderer uses the bake: loading, live lights, sun and light-source shadows.
* `codemp/rd-vulkan/vk_devo_shadow.cpp`: the shadow map image.
* `tools/devojk_menu.py`: generates the DevoJK menu from two simple tables.

### Contributing
Bug reports, suggestions and pull requests are welcome under [issues](https://github.com/Dadunito/DevoJK/issues).

Fixes that also apply upstream are worth sending to [JKSunny/EternalJK](https://github.com/JKSunny/EternalJK) as well.

### Vulkan support
From the EternalJK README by JKSunny: Vulkan support was first started by porting [Quake-III-Arena-Kenny-Edition](https://github.com/kennyalive/Quake-III-Arena-Kenny-Edition), then took its file structure from [vkQuake3](https://github.com/suijingfeng/vkQuake3/tree/master/code), and is now based on [Quake3e](https://github.com/ec-/Quake3e), which is actively maintained and has many additions. A list of those additions is [here](https://github.com/ec-/Quake3e#user-content-vulkan-renderer).

## License
[![License](https://img.shields.io/github/license/Dadunito/DevoJK.svg)](LICENSE.txt)

DevoJK, like OpenJK, is licensed under GPLv2 as free software. You are free to use, modify and redistribute it following the terms in [LICENSE.txt](LICENSE.txt). See [rv-readme.txt](rv-readme.txt) for Raven's original source release notes.

## Author
* **Devoted**
