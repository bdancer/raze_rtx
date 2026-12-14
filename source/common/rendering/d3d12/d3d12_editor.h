#pragma once

#include "zstring.h"

class D3D12RenderDevice;

// In-game RTX editor input/UI driver:
//   Shift-Tab  toggle edit mode (pauses the game, frees the mouse cursor)
//   mouse      highlights the material under the cursor
//   LMB        select it (property panel appears)
//   Q          clear selection
//   -/=        emissive down/up (Shift: bigger steps)   F  full-surface toggle
//   1..6       tint R-/R+/G-/G+/B-/B+                   C  clear override
//   F5         save overrides
void RTXEditor_Tick(D3D12RenderDevice* device);

// renders the ImGui panel into the current frame (call after the 2D pass)
void RTXEditor_RenderUI(D3D12RenderDevice* device);

// consulted by System_WantNativeMouse
bool RTXEditorWantsNativeMouse();

// freezes the texture-animation clock while the editor is active
int RTXEditorFreezeTime(int frametime);

// maps an animation frame's texture name to its animation base, so edits
// apply to the whole animation (fans, blinking lights, ...)
FString RTXCanonicalMaterialName(const char* name);

// human-readable info for a material: dimensions + source file
FString RTXDescribeMaterial(const char* name);
