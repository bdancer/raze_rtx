# Raze RTX

Duke Nukem 3D, path traced. Raze RTX is a fork of the [Raze](https://github.com/ZDoom/Raze) source port with a Direct3D 12 ray tracing renderer. Lamps, signs, fires and lightning light the level, and nothing is baked.

![The rooftop at the start of E1L1, Duke's ship going down behind the fence](docs/e1-ship.webp)

**[Download for Windows](https://dn.bnblab.io/raze-rtx-0.1.0-win64.zip)** (0.1.0, 78 MB) · **[See it moving at dn.bnblab.io](https://dn.bnblab.io)**

In development. Windows and NVIDIA RTX only for now.

<p>
  <img src="docs/storm.webp" width="49%" alt="Lightning striking the wet canyon floor in E4L1"> <img src="docs/e1-stand.webp" width="49%" alt="The E1L1 snack counter with an Assault Trooper behind it">
  <img src="docs/e1-booth.webp" width="49%" alt="The E1L1 ticket booth under the marquee"> <img src="docs/e1-arcade.webp" width="49%" alt="The E1L1 arcade, the floor lit by a laser shot">
  <img src="docs/rock.webp" width="49%" alt="The E4L1 canyon, its rock carved out of the HD texture"> <img src="docs/puddles.webp" width="49%" alt="Puddles and wet ground in E4L1">
</p>

## What it does

- **Light from the art.** Pixels that glow in a texture become light sources: lamps, signs, fires, explosions, lightning bolts. They are sampled with shadow rays.
- **Displacement.** The relief in the HD textures is cut into real geometry that casts shadows.
- **Rain and puddles.** Water collects in the low parts of a texture, and rain rings bend the reflections.
- **Materials.** Any texture can be a MaterialX Standard Surface, with presets for metals, concrete, water and more.
- **Skies.** Each level can have its own HDRI sky, exposure and bounce strength.
- **DLSS.** Ray Reconstruction denoises and upscales in one pass.
- **[An editor in the game](docs/editor.md).** Press Tab, pick a surface and change its material, light, relief or rain in the picture itself.
- **Duke mods.** Some of EDuke32's additions to the CON language work here too.

The path tracer has been made for and tested with Duke Nukem 3D. Raze's other games are still in the code, with its OpenGL and Vulkan renderers.

## The launcher

One list for every game, add-on, mod and user map it finds. Type a few letters to search, and star the ones you play to keep them at the top. The same files found in two folders show as one entry.

| Installed games first | Searching for "rdrm" |
|---|---|
| ![The launcher with its list of games and add-ons](docs/launcher-start.webp) | ![The launcher after typing rdrm, with REDRUM picked](docs/launcher-search.webp) |

## The material editor

Press Tab in the game and click a surface. Change its reflection, light, relief or rain with sliders, or pick one of more than 50 presets, and see it at once. Undo goes back 200 steps, and everything saves by itself.

[![The editor with a rock wall of E4L1 selected](docs/editor.webp)](docs/editor.md)

**[How to use the editor](docs/editor.md)**

## What you need

- Windows 10 or 11, 64-bit
- An NVIDIA RTX graphics card with a current driver
- Your own copy of Duke Nukem 3D. Steam and GOG copies are found on their own; otherwise put `DUKE3D.GRP` next to `raze.exe`. No game data is included here.
- For the look in the pictures, the [High Resolution Pack](https://hrp.duke4.net). Tick it in the launcher, which can also download it.

## Running it

1. Unpack [the zip](https://dn.bnblab.io/raze-rtx-0.1.0-win64.zip) anywhere except Program Files, because settings are kept in that folder.
2. Run `raze.exe` and press Download next to "NVIDIA DLSS denoiser" (46 MB, from NVIDIA's GitHub, once). Then pick your game.
3. Tick High Resolution Pack. The material, light and relief edits in the zip are made for its textures.

## Keys

| Key | What it does |
|---|---|
| Tab | open or close the editor |
| Shift+Tab | the automap |
| F6 | denoiser on or off |

Edits are saved as plain text in the `rtx` folder beside the game: `materials.txt` for surfaces, `levels.txt` for each level's sky and exposure. The edits seen in the pictures come with the download, not with this repository: copy its `rtx` folder next to a build of your own to get them.

## Building

You need Visual Studio 2022 with the C++ tools, CMake, and the [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) for the denoiser. The SDK is used only by `raze_rtx_dlss.dll`, which the game loads when it starts. Without the SDK that DLL is not built, and the game runs without it, but the picture is noisy while anything moves.

```bat
git clone -b raze_rtx https://github.com/bdancer/raze_rtx.git
git clone https://github.com/NVIDIA/DLSS.git
cmake -A x64 -S raze_rtx -B build -DDLSS_SDK_DIR=%CD%/DLSS
cmake --build build --config Release
```

Then put these next to `build\Release\raze.exe`:

| Files | From |
|---|---|
| `dxcompiler.dll`, `dxil.dll` | a [DirectX Shader Compiler release](https://github.com/microsoft/DirectXShaderCompiler/releases); without them there is no path tracing |
| `zmusiclite.dll`, `openal32.dll`, `libsndfile-1.dll` | a [Raze release](https://github.com/ZDoom/Raze/releases) for Windows |

Raze starts with its Vulkan renderer. To use the path tracer, start the game once, close it, and set this in `raze.ini` (in `Documents\My Games\Raze`):

```ini
[GlobalSettings]
vid_preferbackend=4

[Duke.ConsoleVariables]
d3d12_rt_emissive=1
```

The path tracer is in `source/common/rendering/d3d12`, and its shaders are in the `shaders` folder there.

## Credits

Raze RTX is made by [B&B Lab](https://bnblab.io) on top of other people's work:

- **[Raze](https://github.com/ZDoom/Raze)** by the ZDoom team and contributors, with code from JFDuke, EDuke32, NBlood, Rednukem, PCExhumed, SWP, VoidSW and BuildGDX. See [AUTHORS.md](AUTHORS.md).
- **Build Engine & Tools** Copyright (c) 1993-1997 [Ken Silverman](http://www.advsys.net/ken).
- **Duke Nukem 3D source** (c) 1996-2003 3D Realms.
- **[Duke Nukem 3D High Resolution Pack](https://hrp.duke4.net)** by the HRP team: the textures and models in the pictures.
- **[Dear ImGui](https://github.com/ocornut/imgui)** by Omar Cornut: the editor's interface.
- **[NVIDIA DLSS](https://github.com/NVIDIA/DLSS)** Ray Reconstruction, under NVIDIA's own license. The SDK is not part of this repository.

For the original port, its other platforms and its community, go to [raze.zdoom.org](https://raze.zdoom.org).

## License

As in Raze: code that does not come from Build is under the [GPL v2](package/common/gpl-2.0.txt), and Build code is under Ken Silverman's [BUILDLIC](package/common/buildlic.txt). `raze_rtx_dlss.dll` is separate from the game and under the [MIT license](libraries/raze_rtx_dlss/LICENSE.txt). It is the only part that uses NVIDIA's SDK.

Raze RTX is a fan project, not affiliated with Gearbox, 3D Realms or NVIDIA.
