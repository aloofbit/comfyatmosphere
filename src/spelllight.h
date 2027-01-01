// spelllight: 3D lights for spell effects, drawn by lampglow.cpp's light pass. See spelllight.cpp.
#pragma once

#include <d3d9.h>
#include "lamps.h"

// A world draw about to be forwarded, in the world phase (comfyatmos.cpp's draw hooks). Cheap for draws
// that are not additive spell effects: a few render-state reads and a texture lookup in spelltex's table.
// indexed: DrawIndexedPrimitive / DrawIndexedPrimitiveUP; first/nv: the vertex range the draw reads
// (first = baseVertex + minIndex for indexed draws), as LampDraw; up/upStride: Draw*PrimitiveUP data.
void SpellLightNoteDraw(IDirect3DDevice9* dev, bool indexed, UINT first, UINT nv, const void* up, UINT upStride);

// The lights of the spells seen lately, appended to lampglow's list (kind 2, camera-relative, with their
// glow colour and surface colour). Returns how many were added, at most max.
int  SpellLightGather(const float cam[3], LampLight* out, int max);
bool SpellLightActive();      // a spell light is lit or still fading: lampglow must run this frame
void SpellLightFrameBegin();  // at Present: forget the lights that faded out
void SpellLightReset();       // before Reset / at detach
