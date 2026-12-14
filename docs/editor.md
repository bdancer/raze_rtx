# The material editor

Press **Tab** in the game. The game stops, the mouse pointer appears, and the editor opens on the right. Every change shows in the picture at once. Press Tab again to go on playing.

![The editor with a rock wall of E4L1 selected](editor.webp)

## The first edit

1. Stand where you can see the surface, because you cannot walk while the editor is open. Press Tab.
2. Click a wall, a floor, a sprite or a model. A green line shows what is selected.
3. Choose what to change:
    - **This surface**: only the wall or floor you clicked.
    - **All with this texture**: every place that uses the same texture. The number says how many.
4. Move a slider, or open **Presets** and click one.

There is nothing to save by hand. The editor writes your changes two seconds after the last one.

## Keys

| Key | What it does |
|---|---|
| Tab | open or close the editor |
| Click | select a surface |
| Shift+click | add a surface to the selection, or take it out |
| Q | select nothing |
| Ctrl+Z, Ctrl+Y | undo, redo |
| Ctrl+click on a slider | type the number |
| F6 | denoiser on or off, also outside the editor |

**History** lists every step, and a click on one goes back to it. A whole slider drag is one step.

## Presets

![The presets](editor-presets.webp)

Hover over a preset to see it in the picture, and click to keep it. Type in the search box to find one, for example "oak" or "glass". There are more than 50, from brushed steel and wet asphalt to velvet and neon.

**Save current as preset** keeps the selected surface's settings under a name of your own, in the group "Mine".

The same street with four presets:

| Matte | Satin |
|---|---|
| ![Matte](editor-preset-matte.webp) | ![Satin](editor-preset-satin.webp) |

| Wet | Mirror |
|---|---|
| ![Wet](editor-preset-wet.webp) | ![Mirror](editor-preset-mirror.webp) |

## The Material tab

**Reflection**

| Setting | What it does |
|---|---|
| Reflection | how much the surface reflects |
| Glossiness | 1 is as sharp as a mirror, lower is more blurred |
| Fresnel | on: weak from the front and strong at a shallow angle, like water or glass. Off: the same at every angle |
| IOR | how strong the Fresnel reflection is: water 1.33, plastic 1.46, glass 1.5 |

**Emission**

| Setting | What it does |
|---|---|
| emission | how much light the surface throws into the room |
| emission_color | the color of that light |
| glow | how bright the surface itself looks, when that should differ from the light it throws |
| full-surface emission | the whole texture gives light, not only its glowing pixels |

**Geometry / opacity**

| Setting | What it does |
|---|---|
| opacity, thin_walled | see-through surfaces, and thin sheets such as window panes |
| lets light through | for windows and grates: they are drawn but cast no shadow |
| displacement | how far the texture's relief stands out, in world units. 4 to 16 looks like rock |
| displacement detail | triangle size of the relief. Smaller is finer and slower |
| rain ripples | rings from raindrops on floors |
| rain puddles | water in the low parts of a floor: 0 is dry, 1 is flooded |
| tri-planar mapping | lays the texture on without stretching, at one scale everywhere |
| random tiling | hides the repeat of a texture |

Displacement 0 and 16 on the same wall, in the light of the flashlight:

| 0 | 16 |
|---|---|
| ![Flat wall](editor-relief-0.webp) | ![Wall with relief](editor-relief-16.webp) |

**Advanced** has the other inputs of Autodesk Standard Surface: metalness, transmission, subsurface, sheen, coat, thin film and more. Hover over one to read what it does. The ones marked "not rendered yet" are saved but do not change the picture.

### When a surface does not follow its texture

A surface can have settings of its own, and those win over its texture's. The text under each heading says where the values come from. **Back to the texture's** removes the surface's own reflection or emission values, and **Clear this surface's own values** removes them all.

## The other tabs

**Scene**: sky, exposure and bounced light for this level only, then quality settings for all levels: light bounces, samples, the DLSS mode, the flashlight.

![The Scene tab](editor-scene.webp)

**Light probe**: press **Measure a point** and click somewhere in the picture. The list shows which lights reach that point, how strongly, and what blocks the others. Use it when a place is darker or brighter than you expect.

![The Light probe tab](editor-probe.webp)

**Debug**: shows one part of the picture on its own, such as normals, triangles, bounced light or only the surfaces that give light.

| Normals | Triangles |
|---|---|
| ![Normals](editor-pass-normals.webp) | ![Triangles](editor-pass-triangles.webp) |

| Bounced light, brightened | Emissive surfaces |
|---|---|
| ![Bounced light](editor-pass-gi.webp) | ![Emissive surfaces](editor-pass-emissive.webp) |

**Patterns**: one rule for many textures by name. `EXPLOSION*` covers every frame of every explosion.

**Lights**: every texture in the level that gives light. Click one to select it.

## Where the edits are

Everything is plain text in the `rtx` folder next to `raze.exe`. Copy the folder to share your edits or to keep a backup.

| File | What is in it |
|---|---|
| `materials.txt` | materials, lights, relief and rain |
| `materials.bak` | `materials.txt` as it was before the last save |
| `levels.txt` | sky, exposure and bounced light for each level |
| `presets.txt` | your own presets |
| `emission\` | pictures that say which pixels of a texture glow: `04300.png` is for tile 4300 |

In `materials.txt`, `"#04300"` is a texture by its tile number and `"@E4L1:w2823.4"` is one surface of one level.

If you change a file in `emission\` while the game runs, type `rtx_emission_reload` in the console. After a change to `materials.txt` by hand, type `rtx_load`.
