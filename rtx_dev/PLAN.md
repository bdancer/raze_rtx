# Raze RTX — D3D12 path-traced backend for Raze (Duke Nukem 3D first)

Goal: our own RTX Duke on a clean Raze fork — D3D12 + DXR runtime, DLSS Super
Resolution + DLSS Ray Reconstruction (RR is the denoiser), an in-engine lighting
editor, PBR materials later. OptiX only as an offline ground-truth reference
inside the editor, never in the runtime loop.

Workspace: the repo root (github.com/bdancer/raze_rtx, branch `raze_rtx`); the
folders below sit in it, git-ignored
- `rtx_dev/`         these tools, the dn.bnblab.io site, this plan (tracked)
- `build/`           CMake build dir (VS 2022, x64)
- `gamedata/`        DUKE3D.GRP (copied from Steam World Tour)
- `sdk/DLSS/`        NVIDIA DLSS SDK (nvsdk_ngx headers, nvngx_dlss.dll SR,
                     nvngx_dlssd.dll Ray Reconstruction, nvsdk_ngx_d.lib)

## Architecture facts that shape the plan (from source survey)

- Backend HAL: `DFrameBuffer` (v_video.h) + `FRenderState` (hw_renderstate.h)
  + `IHardwareTexture` + `IBuffer` family. Everything in `source/core/rendering`
  and `common/rendering/hwrenderer` is backend-agnostic. Vulkan backend
  (`common/rendering/vulkan/`, `VulkanRenderDevice`) is the structural template.
- Backend selection: cvar `vid_preferbackend` consumed in
  `common/platform/win32/hardware.cpp::I_InitGraphics()`. We add value 4 = D3D12
  via `Win32D3D12Video : Win32BaseVideo`; window/HWND already exists
  (`i_mainwindow`), `SystemBaseFrameBuffer` handles fullscreen/positioning.
- Scene geometry: sectors triangulated per-Section in `sectorgeometry.cpp`
  (earcut/libtess), cached + dirty-tracked (`MarkDirty`/`ValidateSection`) —
  perfect for persistent BLAS. Frame scene assembled in
  `HWDrawInfo::CreateScene` (hw_drawinfo.cpp): walls/flats/sprites → draw lists.
  Sprites are camera-facing billboards; voxels/models are pre-meshed triangles.
- Portals: mirrors, sector-stack (room-over-room), line-to-line, skybox —
  stencil-based recursion today; in RT these become ray "teleports" or
  pre-instanced geometry per portal link (decide in M2).
- Lighting today is shade-table + fog only (`SetLightAndFog`); GZDoom dynamic
  lights exist but are compiled out. `DFrameBuffer::SetLevelMesh` + Vulkan
  `VkRaytrace` BLAS/TLAS scaffolding exist but are never fed — the pre-carved
  hook for a level mesh producer.
- No D3D/HLSL anywhere; shaders are GLSL. We do NOT port the GLSL scene
  shaders: scene is path-traced (own HLSL), only a minimal raster pipeline for
  the 2D UI path (`hw_draw2d.cpp` gives us all of menus/HUD if FRenderState
  works for it).
- 2D path: `F2DDrawer` command list → `Draw2D(twod, state)` — one textured
  vertex-color pipeline + few blend/stencil modes covers it.

## Milestones

- **M0 — backend skeleton (bring-up).** `Win32D3D12Video`, `D3D12RenderDevice :
  SystemBaseFrameBuffer`, no-op `D3D12RenderState`, sysram buffer/texture stubs.
  DXGI swapchain, clear + present, engine runs game logic with blank screen.
  `vid_preferbackend 4`. Exit: raze.exe boots to a cleared window, log shows
  D3D12 device name.
- **M1 — 2D/UI raster path.** Real texture upload (incl. paletted→RGBA8),
  one PSO family for `Draw2D`, blend modes, scissor/stencil for wipes. Exit:
  menus, console, HUD fully visible on D3D12.
- **M2 — scene geometry capture.** Build LevelMesh producer: per-Section BLAS
  (reuse dirty-tracking), per-frame TLAS (sections + sprite billboards + voxel
  meshes). Material/tile table SRVs (bindless). Portal strategy decided.
- **M3 — primary rays.** Ray-gen pass replaces raster scene: albedo/visibility
  image, sky, animated tile handling. First ray-traced Duke frame.
- **M4 — path tracing.** Emissive/light definitions per map, next-event
  estimation, 1–2 bounce GI, translucency/masked geometry (any-hit), fog as
  participating medium (Build visibility → extinction).
- **M5 — DLSS.** G-buffer outputs (depth, motion vectors, normal/roughness,
  albedo), DLSS-RR as denoiser + DLSS-SR upscale; jittered ray-gen; exposure.
- **M6 — lighting editor.** In-GAME editing mode (user notes 2026-08-24): a
  special mode in the running game to show/select/adjust lights, objects and
  materials live — freeze/fly camera, click-pick, property panel, hot reload;
  explicitly includes set/unset/edit of EMISSIVE surfaces and materials
  (override the auto-derived fullbright masks: toggle, scale, tint per tile).
  Per-map/per-tile serialization, OptiX ground-truth reference mode. Shader
  files are already external (shaders_d3d12/) to enable hot reload; the
  capture material already carries emissiveScale for overrides.
- **M7 — PBR materials.** Per-tile material overrides (roughness/metalness/
  emissive), authoring in editor, physical light units pass.

## RT architecture (as built, 2026-08-24)

- **Inline ray tracing** (RayQuery, SM 6.5, DXC-compiled compute shader) —
  no DXR state objects/SBTs. `d3d12_raytrace.{h,cpp}` +
  `shaders_d3d12/d3d12_pathtrace.hlsl` (+ blit).
- **Draw capture**: qualifying 3D draws (perspective viewpoint, textured,
  opaque/masked) are diverted into per-frame capture buffers (engine buffers
  are CPU-mapped upload heaps); one BLAS + TLAS rebuilt per frame (~0.2 ms at
  Duke scale). Non-opaque geometry + any-hit alpha test in traversal handles
  masked walls/sprites/fences. Planned: static/dynamic split with persistent
  BLASes once capture moves to full-level geometry (user note: don't rebuild
  static things per frame — agreed, deferred until geometry has stable identity).
- **Emissive materials are first-class**: RTCaptureMaterial carries
  texture/bright/emissiveScale; emitters are importance-sampled through a
  per-frame **light BVH** (power+bounds nodes, stochastic power/dist^2
  traversal) — scales to thousands of lights. Same static/dynamic split
  planned as for BLASes.
- **Bindless textures**: persistent region [0..8192) of the shader-visible
  heap mirrors the CPU SRV slots 1:1; slot index = texture index in shaders.
- **Sky**: miss shader samples the captured sky texture (cylinder approx) or
  a baked equirect HDRI `rtx/sky.pfm` when present. `+d3d12_rt_dumpsky 1`
  dumps the engine sky to `rtx/sky_dump.ppm`; `tools/make_sky_hdri.py`
  (Real-ESRGAN 4x when tools/realesrgan/ present, else lanczos) bakes the
  HDRI with HDR-boosted emitters. Works as template for the M6/M7 asset
  enhancement pipeline; external photographic HDRIs drop in the same way.
- Path: NEE (light tree + cosine sky) + N-bounce GI (`d3d12_rt_bounces`),
  accumulation when camera still, ACES tonemap. Cvars: d3d12_rt (on/off),
  d3d12_rt_mode (0 path/1 primary/2 debug), d3d12_rt_exposure, _sky,
  _ambient, _emissive, _hdri_scale, _accum; `d3d12_rt_info` ccmd prints
  capture stats.
- **Auto-emissive materials** (2026-08-24): per-texture masks built on first
  RT use — exact fullbright-palette detection for classic art, photometric
  luminance fallback (`d3d12_rt_emissive_lum`) for true-color art (WT
  hightiles, where palette matching can't hit fullbright indices). Feeds the
  light BVH; verified on E1L2 (glowing ceiling lights the corridor with
  colored bounce). These are the DEFAULTS the M6 editor overrides per
  material (set/unset/scale/tint — explicit user requirement).
- **Known gaps**: translucents (glass) invisible in RT; models/voxels not
  captured; mirrors render black; weapon flash tints ignored; RGBA32F HDRI
  could be fp16; photometric emissive can false-positive on bright non-lights
  (editor override is the fix).

- **M5 DLSS-RR done** (2026-08-24): path tracer renders at DLSS-optimal
  reduced res with Halton jitter, outputs HDR radiance + G-buffers (albedo,
  spec, world normals, roughness, linear view depth, camera-reprojection
  motion vectors); NVIDIA Ray Reconstruction denoises + upscales (subsumes
  SR); tonemap is a post-RR compute pass. NGX wrapper in d3d12_dlss.{h,cpp}
  (HAVE_DLSS auto-detected at sdk/DLSS; nvngx_dlss.dll + nvngx_dlssd.dll
  next to exe; static-CRT nvsdk_ngx_s.lib). cvar d3d12_rt_dlss (default 3 =
  performance, 1 = quality; 5 = DLAA; 0 = accumulation fallback). Verified: 2560x1440 ->
  3840x2160, noise-free output on E1L2. Untested in stills: motion-vector
  correctness under movement (sprite MVs are camera-only -> possible slight
  ghosting on moving actors; capture-level MVs would fix).

- **M6 core done** (2026-08-24): in-game RTX editor. GPU crosshair pick
  (path tracer writes material index -> readback -> texture name), overlay
  via engine 2D/font, override model {emissiveScale, tint, fullEmissive}
  keyed on texture name, applied at capture over the auto masks, persisted
  in rtx/materials.txt (auto-load). Commands: rtx_edit, rtx_emissive,
  rtx_emissive_adj, rtx_tint, rtx_full, rtx_clear, rtx_save/rtx_load —
  all bindable to keys.
- **M6 mouse UI done** (2026-08-24, commits 40006b7 + 009717b): Shift-Tab
  toggles edit mode (pauses game, frees OS cursor via System_WantNativeMouse
  chain); hover pick follows the mouse; all surfaces sharing the hovered
  material highlight GOLD in the path-traced image (selection = GREEN,
  markers ride the material tint alpha byte); LMB selects, Q deselects;
  property panel with [-]/[=] emissive (Shift = big), [1..6] tint RGB,
  [F] full-surface, [C] clear, [F5] save. Input is polled via async key
  state in the backend; the editor is MODAL — D_ProcessEvents swallows
  Shift-Tab always and all game keys while editing (except Escape/console),
  so Tab-automap etc. can't trigger. Still open for M6+: point-light
  placement (position/radius/color entities fed into the light tree),
  per-map overrides, clickable widgets, OptiX reference mode.

## Status log

- 2026-08-24: **M2+M3+M4 done** (screenshot-verified on E1L1): debug mode
  proves BLAS/TLAS + alpha-tested traversal (fence holes); primary mode shows
  fully textured ray-traced scene; path mode shows sky-lit scene with soft
  falloff, HDRI sky, accumulation. HUD/weapon composite on top. Sky bake
  pipeline live (ESRGAN-enhanced). Next: emissive masks from fullbright
  palette entries (interiors are ambient-only until then), then M5 DLSS.

- 2026-08-24: Baseline Raze master builds (VS2022) and runs Vulkan on RTX 4070
  Ti with Steam DUKE3D.GRP. zmusiclite.dll must sit next to raze.exe (repo only
  ships the .lib; DLL taken from old install / official release zip). M0 begun.
- 2026-08-24: **M0 done.** Branch `rtx`. New backend: `vid_preferbackend 4`
  (set in raze.ini — the `+cvar` form runs after video init, too late).
  Files: `source/common/rendering/d3d12/` (renderdevice, renderstate, buffers,
  hwtexture) + `common/platform/win32/win32d3d12video.h`; wired in
  `hardware.cpp`, `v_video.cpp`, `source/CMakeLists.txt` (links d3d12+dxgi).
  Verified in raze.log: "Direct3D 12 device: NVIDIA GeForce RTX 4070 Ti,
  Feature level 12_1, DXR raytracing tier 1.1"; engine runs game logic against
  the stub renderer, swapchain clears deep purple and presents, resize works.
  `d3d12_debug 1` cvar enables the debug layer. Next: M1 (2D/UI pipeline —
  texture upload, one PSO family for hw_draw2d, blend/scissor/stencil).
- 2026-08-24: **M1 done, exceeded scope.** Real D3D12 pipeline: upload-heap
  buffers (`d3d12_buffers`), on-demand BGRA8 texture upload from FTexture
  (`d3d12_hwtexture`), generic input layouts from SetFormat, PSO cache keyed
  on blend/topology/stencil/format, per-draw CBV ring, viewpoint CBV captured
  via IDataBuffer::BindRange, HLSL port of main.fp's 2D color math
  (`d3d12_shaders.h`). Menus/HUD verified pixel-correct by screenshot.
  **Bonus: the entire 3D scene rasterizes through the same path** (scene draws
  use the same FRenderState + viewpoint buffer), so D3D12 renders full
  gameplay (E1L1 verified) — with artifacts: depth test not yet enabled
  (EnableDepthTest ignored; PSO variants needed), no fog/shade curve beyond
  vertex color, palette-indexed mode stripped to BGRA. Gotchas learned:
  `SetViewportRects(nullptr)` must be called each frame or mScreenViewport
  is 0×0 and nothing draws; Raze input is raw-input based (SendInput needs
  focus — use `-map E1L1` to boot into a level for testing); frames fully
  synchronized (WaitForGpu per frame) for now.
  Depth testing added after all (PSO variants for depth enable/write/func,
  CT_Depth clears) plus the GL→D3D clip-space z remap in the vertex shader
  (`o.pos.z = (z + w) * 0.5` — engine matrices target GL's [-w,w]); verified
  by screenshots: correct occlusion, sky dome, no near-plane clipping.
  The D3D12 raster fallback is now the visual baseline to compare the path
  tracer against. Next: M2 (BLAS/TLAS geometry capture from SectionGeometry).
- 2026-08-24: User playtest: no sound — raze.exe needs `openal32.dll` and
  `libsndfile-1.dll` next to it (like `zmusiclite.dll`, not shipped in repo;
  copied from the old install). "Sound init failed. Using nosound." in the
  log is the tell. Fixed and verified (OpenAL opens the Realtek device).
- 2026-08-24: User playtest found missing wall faces. Root causes fixed:
  (1) ALL Build walls draw as DT_TriangleFan (`hw_walls.cpp:120`) which D3D12
  lacks — emulated via a shared static fan index buffer ([0,i+1,i+2] pattern,
  drawn as indexed triangle list with BaseVertexLocation = fan start; device
  `GetFanIndexBuffer()`, up to 8192 verts). Portal stencils also use fans.
  (2) That exposed a second bug: sky went white because the sky-portal
  depth-restore pass uses `SetColorMask(0,0,0,1)` (alpha-only) and the PSO
  key only had an on/off mask bit — now a 4-bit RGBA write mask matching
  D3D12_COLOR_WRITE_ENABLE_*. Also SF_DepthMaskOff now respected in
  SetStencil. Screenshot-verified: fences/masked walls present, sky correct.
