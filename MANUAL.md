# DevoJK manual

A short guide to what DevoJK adds and how to set it up. Everything here can be changed in the game under **Setup → DJK Settings**, which has two pages: **Vulkan** (the renderer) and **DevoGI** (lighting, baking, sabers and motion blur).

## What is DevoGI?

DevoGI gives every map new lighting. It works out how light bounces around the map (global illumination), with soft shadows, darker corners and colour picked up from the walls. All of it is worked out once per map, "baked", and saved next to the map as a `_GI.DAT` file. After that, the map loads at normal speed with its new lighting.

### Rend2 maps are left alone

Some maps are made for rend2 and bring their own modern lighting: HDR lightmaps (`maps/<map>/*.hdr`), a light grid and vertex light (`*.raw`). DevoGI switches itself off on those maps automatically, in both performance modes, and they keep the lighting their author made. Reflection probes alone (`cubemaps/<map>/`, which PBR texture packs add for the original maps) don't count: those maps still get DevoGI.

## Performance mode

The most important setting, at the top of the DevoGI page. High spec is the default; choose Low spec on older PCs and integrated graphics.

| | Low spec | High spec |
|---|---|---|
| Cvar | `r_devoGI_live 0` | `r_devoGI_live 1` |
| Sun and light sources | baked | drawn live |
| Shadows from players | from the sun, and from lights close to you (soft, real-time) | from the sun, and from lights close to you |
| Bounce light | baked | baked, plus soft sky light |
| Baked file | `maps/<map>_LO_GI.DAT` | `maps/<map>_HI_GI.DAT` |
| Cost | as fast as the original game | a few frames per second |

High spec also needs **Normal maps**, **Specular maps** and the **GPU dynamic light method**, all on by default.

### How high spec handles light sources

The work is split by distance, so far-away light sources cost nothing:

* **Far away:** the light source's light and its soft shadows are baked.
* **In view:** the light source is also drawn live for its shine, but it keeps its baked shadows. Every light source gets a baked mask of where its light really reaches, so its live light never shows through walls. Each spot shows the highlights of its 8 strongest light sources.
* **Right by you:** up to 4 nearby light sources (the map's lights, sabers, blaster bolts) also throw the shadows of anything that moves: players including yourself, weapons and doors. The level itself never has to be drawn for these shadows, since its own are baked. That keeps them cheap.

## Baking

The first time a map loads with a performance mode it hasn't been baked for, the game bakes it and shows a progress bar. How long that takes depends on the map, the PC and the **Lightmap detail** setting: at 12x, a map like ffa3 takes about 5 to 8 minutes and up to 9 GB of RAM.

Settings marked **(rebake)** in the menu change the baked file. A map bakes again the next time it loads after you change one.

### Which bake should I use?

There are three bake qualities. Pick by this list, top to bottom:

1. **EQ bake** (extreme quality), in the **Precompile tool**: **the best, use it if you can.** Choose it whenever your disk space and time allow it. It takes hours per map (leave it running overnight), and each file is large: about 0.5 GB for a duel map, 1.5 to 2 GB for a big one, per performance mode. Its light is the smoothest and most exact.
2. **Normal bake**, by the game itself: **if you can't do EQ**, just load the map and let the game bake it (a few minutes). Precompile's plain **Bake** button makes the same thing. It looks good, with a little more grain in corners and coloured light.
3. **Fast bake**: **don't use it to play.** It is only for testing, and it looks very bad: blotchy, noisy, blurry light at a low resolution. The game keeps using a fast bake until a Bake or EQ bake replaces it, so a map you fast baked stays ugly until you bake it again.

The game always makes a normal bake on its own. It never makes a fast one.

### Bake in the game, and the prebake set

* **Bake in the game** (`r_devoGI_prebake`): On bakes missing maps as they load. Off never bakes in the game. A map without a baked file then keeps its original lighting, and you prepare files with the Precompile tool instead.
* **Prebake set** (`r_devoGI_prebakeSet`): what to bake when a map loads.
  * **Current mode** (default): only what your performance mode needs.
  * **High spec** or **Low spec**: that version too.
  * **Both**: both versions. Switching performance mode later never waits, but the first load takes twice as long.

### The Precompile tool

`Precompile Shaders.exe` sits in the game folder next to `mapcompiler.exe`. It bakes many maps in one go, outside the game, while you do something else.

1. Start it. It lists every map it finds: the original game's, and those in any map packs (pk3 files) in `base` and `EternalJK`.
2. Tick **High spec** and/or **Low spec** for the maps you want (a column's title ticks the whole column).
3. Press one of the bake buttons. The maps bake one after another, and **Stop** ends the bake that's running.
   * **EQ bake**: extreme quality, **the recommended bake** if you have the disk space and the time. It takes hours per map, so leave it running overnight.
   * **Bake**: normal quality, the same as the game's own bake. Use it when EQ takes too long or the files would be too big.
   * **Fast bake**: **for testing only, not for playing.** It looks very bad, and the game keeps using it until you bake the map again with Bake or EQ bake.
   * **Delete**: moves the ticked bakes to the Recycle Bin.

It reads your settings from `EternalJK/eternaljk.cfg`, so the files it makes are exactly what the game expects. Change bake settings in the game first, then prebake.

The computer doesn't go to sleep while a bake runs. Under **Settings**:

* **Close to tray**: closing the window keeps the bake running in the notification area.
* **Go to sleep after the bake is finished**: when the bake is done, a small window counts down 30 seconds and then puts the computer to sleep. **Cancel** (or Esc) keeps it awake, **Sleep now** doesn't wait.

**Guess missing lights** (off every time the tool starts): for old maps made before DevoJK. Where a map comes out clearly darker than the original, because the original compile removed its light entities, it adds one or two big, dim filler lights per room, never out in the sun or under the sky. Maps lit for DevoJK don't need it. The game's own bake does this by default (`r_devoGI_guessLights`).

Rend2 maps show up in the list as **Rend2 map, \*.HDR and \*.RAW detected, not recommended to bake**, and **All** skips them. The game keeps their own lighting either way.

### Texture packs

Texture and shader packs work the way the game loads them: the pk3 files of a folder are read in alphabetical order and each one overrides the ones before it, which is why packs are named `zzz_something.pk3`. Packs bigger than 2 GB are fine. PBR material files (`shaders/<name>.mtr`) are used in place of the `.shader` file of the same name, by the game and by the baker alike.

Every bake remembers which textures and shaders it was made from. When a pack added later replaces some of them, nothing is baked again by itself: the game asks **Texture and shader change detected. Rebake?** when the map loads, and the Precompile tool asks the same when it opens. Answer No to keep the existing lighting.

## Recommended settings

These are the defaults, and what DevoJK was tuned with.

| Setting | Recommended | Notes |
|---|---|---|
| Performance mode | Low spec on older PCs, High spec on a decent graphics card | |
| Lightmap detail | 12x | Use 4x on a PC with less than 16 GB of RAM |
| Light source brightness | 1.5 | 1 matches the original map; higher makes indoor light brighter and reach further |
| Bounces | 16 (low spec), 24 (high spec) | |
| Rays per sample | 128 | |
| Shadow smoothing | 2 | |
| Ambient occlusion | 1.6, reach 256 | |
| Sky light | 0.5 (low spec), 6 (high spec) | |
| Sun shadow detail | 2048 | 4096 for very sharp sun shadows |
| Near-light shadows | 4, detail 512, range 4096 | Fewer or a shorter range for more frames per second |
| Reflections (cube mapping) | On | |
| Ray-traced reflections | On, quality 0.5 | Quality 0.25 or Off on integrated graphics; 1 on a strong card |
| Bloom and dynamic glow | On, glow 0.4 | |
| Anti-aliasing | 4x | 8x is smoother but slower |
| Anisotropic filtering | 8x | |
| Supersampling | Off | Very slow |
| Screen-space AO | Off | DevoGI already bakes its own |

## Sabers

On the DevoGI page:

* **Saber trail** `cg_saberTrail`: SFX (3, the default) is the modern look. Its trail now only shows while you swing, like the classic one.
* **Saber trail length** `cg_saberTrailLength`: 1 is normal, 2 is twice as long (1.68 by default).
* **SFX saber core / glow width / glow strength** `cg_shaderSaberCore`, `cg_shaderSaberGlow`, `cg_shaderSaberGlowAlpha`: lower the glow strength if the white core disappears against bright, sunlit walls.

## Motion blur

On the DevoGI page, below the reflection settings. On by default. It works with DevoGI off too.

* **Motion blur** `r_motionBlur`: blurs the 3D view along each pixel's motion on screen. The HUD and your first-person weapon stay sharp. Takes effect after Apply.
* **Camera blur** `r_motionBlurCamera`: blur from moving and turning the view (0.5).
* **Character blur** `r_motionBlurCharacters`: blur of other players and NPCs moving (3).
* **Own character blur** `r_motionBlurPlayer`: blur of your own character in third person (0.1), so it stays nearly sharp even when the camera swings around it.
* **Longest blur** `r_motionBlurRadius`: the longest blur in pixels at 1080p (32). Higher allows longer streaks on fast characters. Takes effect after Apply.

The blur is as long as the motion during `r_motionBlurShutter` milliseconds (8), so it looks the same at any frame rate. `r_motionBlurSamples` (12) sets how smooth it is.

## Reflections

On the DevoGI page, above motion blur.

* **Ray-traced reflections** `r_devoRT`: on by default. Shiny floors, walls and glass reflect the map itself. Each reflection is a ray shot into the map's geometry, so a reflection doesn't stop at the edge of the screen, and things behind you or around a corner show up too. Where the reflected spot was on screen in the last frame, its colour comes straight from the picture; elsewhere it comes from the map's textures and baked light. Where a ray hits nothing (the sky, or very far away), the map's cubemap shows. Off: cubemap reflections only. Takes effect after Apply.
* **Reflection quality** `r_devoRTQuality`: how many rays are shot. 0.5 (the default) is one ray for every 2x2 pixels, 0.25 one for every 4x4, 1 one for every pixel. Higher gives sharper reflections, lower softer and faster ones. On integrated graphics 0.25 is a good start; on a strong graphics card 1 is affordable. Takes effect after Apply.
* Glass shoots its own ray for every pixel, whatever the quality, and always keeps a faint grey body, so a pane never looks like an empty frame.
* Players, NPCs and the map's own pieces all show in the reflections. Players and NPCs are rough shapes there, about their size and colour. Doors and lifts are not in the reflections yet.
* The cubemaps are taken once when the map loads (256 pixels a side) and only fill in where the rays find nothing.
* Reflections follow the material: they bend with its normal map, blur where it is rough, and fade in its dents, its AO and in shadow. With a PBR texture pack this shows most: worn metal and wood look like metal and wood, not like glass over them.
* With ray-traced reflections off, the cubemap reflections are a little stronger, so surfaces look about as shiny as with the rays.

## Renders

`fullrender` (console) saves one picture at the highest quality the renderer can make, whatever your settings say. Nothing in your config is changed: the video restarts into the highest settings, the picture is taken, and the video restarts back to yours.

* `fullrender image`: the current view, as `screenshots/render_<date>.jpg`.
* `fullrender spots x y z yaw [x y z yaw ...]`: the same at up to 32 places in one go, given as `setviewpos` takes them (`viewpos` shows where you stand). Needs cheats, so load the map with `devmap`. The files end in `_spot1`, `_spot2` and so on.

What the picture gets: the window's full size (even with a lower resolution scale), the most anti-aliasing that fits a fifth of the graphics memory, the sharpest sun shadows with the far range, all four near-light shadows, ray-traced reflections at one ray per pixel with the longest reach, the sharpest texture filtering, motion blur with 64 samples and a light ambient occlusion. The game stands still for a few seconds per picture, longer on weak graphics cards.

## Brightness and glow

The picture is drawn in a floating-point colour buffer (`r_hdr 1`), so light brighter than white is kept until the very end instead of being cut flat.

* **Bloom strength** `r_bloom_intensity` (DJK Settings, Vulkan page): how strongly bright surfaces glow, 0.06 by default (0.01 to 0.25). The glow keeps the colour of what it comes from, never turns white and never pushes anything past white: sunlit sand glows warm with a fine edge. Changes show at once.
* **Highlight roll-off** `r_devoToneKnee`: where a soft shoulder starts for the brightest parts of the picture, as a share of white (1 by default, which is off; 0.9 gives a gentle shoulder). Brightness above it bends gently towards white instead of clipping. Changes show at once.

## Switching DevoGI off and on

**DevoGI lighting** `r_devoGI` (DJK Settings, DevoGI page). Off shows each map's original lighting. Takes effect after Apply.

## All DevoJK settings

For the console or an autoexec.

| Cvar | Default | What it does |
|---|---|---|
| `r_devoGI` | 1 | DevoGI on or off |
| `r_devoGI_live` | 1 | Performance mode: 0 low spec, 1 high spec |
| `r_devoGI_prebake` | 1 | Bake missing maps in the game |
| `r_devoGI_prebakeSet` | 0 | 0 current mode, 1 high spec too, 2 low spec too, 3 both |
| `r_devoGI_scale` | 12 | Lightmap detail, 1 to 16 |
| `r_devoGI_rays` | 128 | Rays per bounce-light sample |
| `r_devoGI_lampBoost` | 1.5 | Light sources this much brighter than the original map, reaching further too |
| `r_devoGI_normalMaps` | 1 | How strongly normal maps (`.mtr` normalMap, or a texture's `_n` / `_nh` twin) shape the baked light, 0 = flat |
| `r_devoGI_bounces` | 16 | Light bounces, low spec |
| `r_devoGI_liveBounces` | 24 | Light bounces, high spec |
| `r_devoGI_aa` | 2 | Shadow smoothing, 0.5 to 4 |
| `r_devoGI_ao` / `r_devoGI_aoDistance` | 1.6 / 256 | Corner darkening and its reach |
| `r_devoGI_sky` / `r_devoGI_liveSky` | 0.5 / 6 | Sky light, and its high spec multiplier |
| `r_devoGI_saturation` | 1.6 | Colour picked up by bounced light |
| `r_devoGI_sheen` | 0.12 | Faint glossy pick-up |
| `r_devoGI_intensity` / `r_devoGI_exposure` | 1 / 1 | Bounce strength, overall brightness |
| `r_devoGI_gpu` | 1 | Bake on the graphics card |
| `r_devoGI_progress` | 1 | Progress bar while baking |
| `r_devoGI_rebuild` | 0 | Set to 1 to bake the next map again |
| `r_devoGI_sunShadow` | 1 | Live sun shadows (high spec) |
| `r_devoGI_lowShadows` | 1 | Low spec: players and NPCs cast soft real-time shadows from the sun and nearby light sources; everything else stays baked. Light sources need a bake made with this version |
| `r_devoGI_sunStrength` | 1 | Brightness of the live sun (high spec), no rebake needed |
| `r_bloom_intensity` | 0.06 | With bloom on: how strongly bright surfaces glow, in their own colour (0.01 subtle, 0.25 very strong) |
| `r_devoToneKnee` | 1 | Highlight roll-off: where the soft shoulder for the brightest parts starts, 1 = off |
| `r_devoGI_guessLights` | 1 | In-game bake: one or two dim filler lights per room where an old map came out much darker than the original |
| `r_devoGI_sunShadowSize` | 2048 | Sun shadow detail |
| `r_devoGI_sunShadowRange` / `...RangeFar` | 1382 / 4096 | Reach of the sharp and the coarse sun shadows |
| `r_devoGI_sunShadowFar` | 0 | Distant live sun shadows: a second, coarser sun shadow map beyond the sharp one (off: baked sun shadows further out, one sun view less per frame) |
| `r_devoGI_lampShadows` | 4 | Lights close to you that throw moving shadows, 0 to 4 |
| `r_devoGI_lampShadowSize` | 512 | Their shadow detail |
| `r_devoGI_lampShadowRange` | 4096 | How close a light must be |
| `r_devoGI_itemShadowRange` | 3072 | Pickup items (weapons, medpacks, ammo) throw shadows from lights this far away |
| `r_resolutionScale` | 100 | With Desktop Resolution: draw at this percent of the desktop resolution, stretched to the screen (below 100 faster, above 100 sharper). In Setup, Video: Resolution Scaling |
| `r_devoLights` | 0 | Preview the map's lights as plain dynamic lights (for mappers) |
| `r_devoDepthPrepass` | 1 | Draw the map's depth first, so each pixel is lit only once (same picture, faster) |
| `r_devoShadowDepthOnly` | 1 | Draw shadow maps with a depth-only program (same shadows, faster) |
| `r_devoProfile` | 0 | Show on screen how many milliseconds the graphics card spends on each part of a frame |
| `r_devoGI_tileStats` | 0 | Print how many light sources the screen tiles carry |
| `r_devoRT` | 1 | Ray-traced reflections; 0 = cubemaps only |
| `r_devoRTQuality` | 0.5 | Reflection rays as a share of the screen's size each way, 0.25 to 1 |
| `r_devoRTView` | 0 | Test views of the reflection rays: 1 how far they went, 2 how much work they were, 3 what they see |
| `r_motionBlur` | 1 | Motion blur of the 3D view |
| `r_motionBlurCamera` | 0.5 | Strength of the camera's blur, 0 to 2 |
| `r_motionBlurCharacters` | 3 | Strength of other players' and NPCs' blur, 0 to 6 |
| `r_motionBlurPlayer` | 0.1 | Strength of your own character's blur in third person, 0 to 2 |
| `r_motionBlurRadius` | 32 | Longest blur in pixels at 1080p, 8 to 64 |
| `r_motionBlurShutter` | 8 | Blur length: the motion during this many milliseconds |
| `r_motionBlurSamples` | 12 | Samples per pixel, 4 to 32 |

## For mappers

DevoQ3Map2 ships the same baker: `mapcompiler -devogi [-live] [options] maps/mp/yourmap.bsp` writes the bake file (`<map>_HI_GI.DAT` with `-live`, `<map>_LO_GI.DAT` without). Ship it inside your pk3 next to the bsp, and players get the new lighting with no bake at all. Run `mapcompiler -help devogi` for every option.

The sun comes from the sky shader's `q3map_sun` (or `q3map_sunExt`, `sun`, `q3gl2_sun`). A sky without one still gets a sun when its sky box has one painted in: the baker looks for a small, burnt-out white spot above the horizon and lights the map from there. Give the sky shader a `q3map_sun` line to set the sun yourself.
