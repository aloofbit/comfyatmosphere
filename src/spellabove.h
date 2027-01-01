// spellabove: the spell effects drawn above the mod's night layer (spellabove.cpp).
//
// Night Darkness (lampglow.cpp) multiplies the whole world image, the spell particles the game drew into
// it included, so at night every spell looks as dim as the ground. This draws the world's spell effect
// draws into a layer of their own and adds that layer over the finished, darkened world, in two tracks:
//
//   A  fixed-function particles, ground fields (Consecration, ...) and ribbons: no vertex shader, no
//      pixel shader, first texture from the spell table (spelltex.cpp). Budget [spellabove] maxDraws.
//   B  models (the M2 spell views, with M2UsePixelShaders the client's own pixel shader): a vertex
//      shader and/or a pixel shader, first texture from the spell table and a vertex count of a spell
//      view using that texture. Budget [spellabove] maxModels, counted apart so models never take the
//      particles' places.
//
// At night (the last frame's LampGlowDraw applied Night Darkness) an additive spell draw that writes no
// depth is made once into an off-screen layer target (the same size, format and multisample as the world
// target, with the world's depth still bound) with the client's own pipeline state, streams and indices,
// straight through the device's functions; no geometry is copied or read back. With [spellabove] single
// the original draw is not forwarded (the layer draws it once). In FireRays, after the lamps and the
// night's darkness, the rays, the beacons and the saturation, before the UI, the layer is resolved and
// added over the whole screen (ONE/ONE). Only when Night Darkness drew this frame; by day nothing is
// intercepted, the client's draw reaches the screen untouched.
//
// v19-v23 (capture/replay: state shadow, geometry arenas, buffer Lock/Unlock shadow, per-draw replay) were
// replaced by the layer in v24: every Lock of a client buffer stalled the GPU pipeline, and the Unlock
// hook copied megabytes a frame. The state shadow (v19) is kept for classification.
//
// [spellabove] enabled = 0 leaves the game exactly as without this file: every entry point returns at once.
#pragma once

#include <d3d9.h>

// A world draw about to be forwarded (comfyatmos.cpp's draw hooks). True: the draw was made into the
// spell layer AND must not be forwarded now ([spellabove] single, night: the layer draws it once over the
// night layer). False: forward the draw as usual. Cheap for the rest of the world: a shadow read and one
// texture lookup in a table (and nothing at all by day).
bool SpellAboveNoteDrawVB(IDirect3DDevice9* dev, bool indexed, D3DPRIMITIVETYPE prim, INT baseVertex, UINT minIndex,
                          UINT numVertices, UINT startIndex, UINT primCount, UINT startVertex, UINT vertexCount);
bool SpellAboveNoteDrawUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT primCount, const void* verts, UINT stride);
bool SpellAboveNoteDrawIdxUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT minVertex, UINT numVertices,
                             UINT primCount, const void* indices, D3DFORMAT indexFmt, const void* verts, UINT stride);

// Geometry fingerprint of a vertex buffer (spellgeo.cpp table), for spelllight.cpp's model match. -1 when
// the buffer is no spell model; read-only Lock once per buffer object, cached.
// outHash (optional, v9): the FNV-1a 64 hash that was read, for the spell light's diagnostics.
int SpellAboveGeoOfVB(IDirect3DVertexBuffer9* vb, unsigned verts, unsigned stride, unsigned long long* outHash = nullptr);
// v9: how many vertex buffer locks failed so far (diagnostic: geo hits stay 0 when the lock fails).
unsigned SpellAboveVbLockFails();

// Add the frame's spell layer over the back buffer. nightDarkened: LampGlowDraw drew Night Darkness this
// frame (LampGlowNightDarkened); by day nothing is composed, since the world was not darkened.
void SpellAboveReplay(IDirect3DDevice9* dev, bool nightDarkened);
void SpellAboveFrameBegin();   // at Present: the next frame's layer starts empty
void SpellAboveReset();        // before Reset / at detach: release the device's surfaces and the shadow

// --- shadow of the device state (spellabove.cpp, v19) -----------------------------------------------
// comfyatmos.cpp's state hooks call these right before they forward the call, so the shadow always holds
// what the device holds. Each is a few memory writes; null pointers are fine. A state block's Apply, a
// MultiplyTransform or a device Reset goes around the hooks: SpellAboveShadowInvalidate makes the next
// capture re-read the device once (a few hundred Get* calls, not per draw).
void SpellAboveShadowRS(D3DRENDERSTATETYPE st, DWORD value);
void SpellAboveShadowTSS(DWORD stage, D3DTEXTURESTAGESTATETYPE st, DWORD value);
void SpellAboveShadowSamp(DWORD stage, D3DSAMPLERSTATETYPE st, DWORD value);
void SpellAboveShadowTexture(DWORD stage, IDirect3DBaseTexture9* tex);
void SpellAboveShadowVS(IDirect3DVertexShader9* vs);
void SpellAboveShadowPS(IDirect3DPixelShader9* ps);
void SpellAboveShadowVSConst(UINT reg, const float* data, UINT count);
void SpellAboveShadowPSConst(UINT reg, const float* data, UINT count);
void SpellAboveShadowFVF(DWORD fvf);
void SpellAboveShadowDecl(IDirect3DVertexDeclaration9* decl);
void SpellAboveShadowTransform(D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m);
void SpellAboveShadowLight(DWORD index, const D3DLIGHT9* light);
void SpellAboveShadowLightEnable(DWORD index, BOOL on);
void SpellAboveShadowStream(UINT slot, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride);
void SpellAboveShadowIndices(IDirect3DIndexBuffer9* ib);
void SpellAboveShadowViewport(const D3DVIEWPORT9* vp);
// why: 1 a state block's Apply, 2 MultiplyTransform, 3 device Reset / switch, 0 other (counted in the log)
void SpellAboveShadowInvalidate(int why = 0);
// MultiplyTransform changes only the transforms: re-read those instead of dropping the whole shadow
void SpellAboveShadowResyncTransforms(IDirect3DDevice9* dev);
