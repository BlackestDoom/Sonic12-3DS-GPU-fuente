#pragma once
// GPU (PICA200 / citro3d) backend for the RSDKv4 hardware renderer on 3DS.
//
// The engine's hardware render path (inherited from the mobile Retro Engine) builds lists of
// textured quads (gfxPolyList) that sample from one 1024x1024 texture holding every tile and
// sprite sheet already converted to colour with one palette. This module:
//   - owns the citro3d context, shader and render target,
//   - keeps one GPU texture per palette that is actually used (created on demand),
//   - keeps those textures in sync with palette changes (palette cycling, fades) by only
//     rewriting the texels that use a changed colour index,
//   - draws the poly lists, honouring per-scanline palettes (water) with the stencil buffer,
//     and additive / subtractive blending.

#if RETRO_PLATFORM == RETRO_3DS && RETRO_HARDWARE_RENDER

enum HW3DSBlendModes { HW3DS_BLEND_ALPHA, HW3DS_BLEND_ADD, HW3DS_BLEND_SUB };

void hw3ds_Init();
void hw3ds_Exit();

// Must be called whenever the poly lists are emptied (gfxIndexSize = 0).
void hw3ds_ListReset();
// Blend mode for the quads added from now on (the decomp draws everything else as alpha blended).
void hw3ds_SetBlendMode(int mode);
// Must be called after gfxLineBuffer (per-line active palette) changes.
void hw3ds_LinePalettesChanged();

// Called by UpdateHardwareTextures() once texBuffer holds the palette *indices* of the atlas.
void hw3ds_SetAtlas(const unsigned char *linearIndices);

// Counts one logic step (for the performance trace).
void hw3ds_CountLogicStep();

// Draws the current poly lists to the top screen and presents the frame.
void hw3ds_Present();

// Pause menu support: keep a copy of the last frame's poly lists and restore it.
void hw3ds_SaveLists();
void hw3ds_RestoreLists();
void hw3ds_FreeSavedLists();

#define HW3DS_LIST_RESET() hw3ds_ListReset()

#else
#define HW3DS_LIST_RESET()
#endif
