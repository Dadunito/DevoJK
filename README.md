# DevoJK
DevoJK is a Jedi Knight: Jedi Academy multiplayer client by **Devoted**. It's built on [JKSunny's EternalJK](https://github.com/JKSunny/EternalJK) with the Vulkan PBR renderer, which itself builds on [EternalJK](https://github.com/eternalcodes/EternalJK), [jaPRO](https://github.com/videoP/jaPRO) and [OpenJK](https://github.com/JACoders/OpenJK).

Its heart is **DevoGI**, a new ray-traced lighting system.

> **Status:** 0.1.54. Things may still change; feedback is very welcome under [issues](https://github.com/Dadunito/DevoJK/issues).

## What's new in 0.1.54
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
* **redsaurus and [JKEnhanced](https://github.com/JKEnhanced/OpenJK)**, for SFX sabers.
* **The [q3map2](https://github.com/isRyven/map-compiler) authors**, id Software, ydnar, the NetRadiant team, Aciz and ryven, whose compiler DevoQ3Map2 builds on.
* **Raven Software and Activision**, for making Jedi Academy and releasing its source code.

## For players
1. Download the latest release, or build DevoJK yourself (see below).
2. Copy the files into your Jedi Academy `GameData` folder. For Steam, that's `<Steam Folder>/steamapps/common/Jedi Academy/GameData/`.
3. Run `eternaljk.x86_64.exe`. The Vulkan renderer is selected with `cl_renderer rd-vulkan`.
4. Go to Setup → DevoJK and pick your **Performance mode**. The [manual](MANUAL.md) explains the rest.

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
