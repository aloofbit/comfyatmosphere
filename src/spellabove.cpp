// spellabove: the spell effects drawn above the mod's night layer.
//
// Night Darkness (lampglow.cpp) multiplies the whole world image, the spell particles the game drew into
// it included, so at night every spell effect turns as dim as the ground. This draws the world's spell
// effect draws into a layer of their own and adds that layer over the finished, darkened world:
//
//   layer    In the world phase (after the sky, before the world ends), a draw is a spell effect when its
//            first texture is one of the client's spell model textures (spelltex.cpp: FNV-1a of the top
//            mip, baked offline from every Spells\*.m2). Two kinds of draws, two rules and two budgets:
//
//            A  fixed-function particles, ground fields (Consecration, ...) and beam ribbons: no vertex
//               shader, no pixel shader. Taken on the texture alone when [spellabove] ff is on; at most
//               [spellabove] maxDraws in one frame.
//            B  models (the M2 spell views; with M2UsePixelShaders the client's own pixel shader): a
//               vertex shader and/or a pixel shader. Taken when the texture is a spell texture and the
//               draw's vertex count (or its vertex buffer's) is one of the spell views using that
//               texture, when [spellabove] models is on; at most [spellabove] maxModels in one frame,
//               in its own count so models can never take the particles' places.
//
//            Only additive draws that write no depth are taken (ALPHABLENDENABLE, BLENDOP_ADD,
//            DESTBLEND_ONE, SRCBLEND_ONE or SRCALPHA, ZWRITEENABLE off, depth test on - every spell draw
//            the client makes): they can be summed into an empty layer and added to the scene unchanged.
//            The draw is made into an off-screen layer render target with the client's own pipeline
//            state, streams and indices, straight through the device's functions (comfyatmos.cpp's
//            SpellAboveRaw*): no geometry is copied or read back, no buffer is Locked, and the draw is
//            rasterised once instead of twice ([spellabove] single). The layer has its own plain INTZ
//            depth texture; at the frame's first spell draw the world's depth (the client's bound depth
//            surface) is copied into it, and the layer's draws test against that snapshot (LESSEQUAL,
//            no depth write), so fragments behind a wall or a body never reach the layer - exactly as the
//            client's own spell draws are tested against the world's depth buffer.
//   compose  After LampGlowDraw (the night's darkness and the lamps), the rays, the beacons and the
//            saturation, on the back buffer that now holds the finished world: the layer is resolved and
//            added over the whole screen with ONE/ONE blending, then the device state is put back. The
//            composite is a plain additive copy: the layer already holds only what the world does not hide.
//
// By day, indoors and in debug views Night Darkness does not run (LampGlowNightDarkened is false), the
// world was not darkened, and no draw is intercepted: the client's own draw reaches the screen untouched.
//
// v32 (the spell layer, rebuilt cleanly on plan 1): an independent spell layer, rasterised once, with
// no CPU read-back at all.
//   * the layer is a plain (non-multisampled) target the size and format of the world's, cleared to black
//     when the frame's first spell draw comes. Its own plain INTZ depth texture is the layer's depth
//     record: the layer's draws write their z into it (see below), the composite reads it back on the GPU;
//   * each matched additive draw is made into the layer with the client's own pipeline state, streams and
//     indices, through the device's functions (comfyatmos.cpp's SpellAboveRaw*), and the original draw is
//     swallowed ([spellabove] single = 1), so every effect is rasterised once. In the layer's pass the
//     depth test is off (ZFUNC ALWAYS) and the depth write is on, the stencil is off: no depth test can
//     lose an effect, and every fragment records its own z in the layer's depth texture. Nothing is
//     copied, Locked or read back to the CPU;
//   * in FireRays (after the night layer, lamps, rays, beacons and saturation, before the UI) the layer is
//     resolved into a plain texture and added over the whole screen with a shader quad: s0 the layer's
//     colour, s1 the effects' depth (the layer's depth texture), s2 the world's depth (depth.cpp's
//     resolved DepthWorldTexture). The pixel shader keeps a pixel only where the effect is not behind the
//     world (layerDepth <= worldDepth + a small epsilon) and adds the premultiplied colour (ONE/ONE):
//     out = scene + layer.rgb * visible. If either depth texture is missing the same texture goes into s1
//     and s2, so nothing is hidden and the effects stay bright;
//   * there are no self tests, probes, read-backs, markers, bisects or safety nets, and the layer never
//     switches itself off. The only fallback is a missing layer depth surface: the draws then go without
//     depth and the composite hides nothing.
//
// History: v24-v27 tried a multisampled layer sharing the client's multisampled depth (the client's draws
// wrote nothing into it); v28-v31 used the plain layer with a copied world depth and depth tests, plus
// self tests, a depth probe, a bisect and a safety net whose diagnostics themselves hid the effects or
// made them show through objects. v32 keeps the plain layer and drops the depth copy, the depth test in
// the layer's pass and every diagnostic; occlusion is decided once, in the composite shader, against the
// world depth.
//
// v33 (diagnostic): v32 ran, the layer was drawn into and composited, yet no effect was seen. The
// composite's depth compare (s1 the layer's depth, s2 the world depth) is the only thing that can hide
// every pixel, so v33 does NOT apply it: the composite adds the layer's colour unconditionally again (as
// v27 did, so the effects are expected to show and be unoccluded), and on a handful of frames (the first
// two with a layer, then one every 5 s, eight in all) it measures the three textures with one read-back:
//   * the resolved layer colour: how many pixels are not black;
//   * a full-screen quad into a plain A8R8G8B8 target sampling the layer colour (s0), the layer depth
//     (s1) and the world depth (s2): R = layer depth, G = world depth, B = (layerDepth <= worldDepth +
//     0.0002), A = layer colour red. The log gives the ranges and averages of both depths and, at the
//     pixels where the layer has colour, how many the comparison keeps or hides, with a few samples.
// The read-back is for the log only; it is taken after the composite and the state block puts everything
// back. Once the numbers are known, the hiding comes back with the right compare.
//
// v34: the diagnostics showed why v32 hid every effect: the layer's depth record held ~0.99 everywhere
// while the world's depth is ~0.93, because the layer's pass had the depth test off (ZFUNC ALWAYS) and the
// depth write on, so every fragment wrote its z in draw order and the LAST fragment won - the big faint
// glow/decal quads (z near the far plane) drawn after the particles overwrote the particles' depth. v34:
//   * the layer's depth texture is cleared to 1.0 with the colour once a frame, the layer's pass keeps
//     ZWRITEENABLE on but tests LESSEQUAL, so the NEAREST layered fragment keeps the pixel's depth (and a
//     farther fragment drawn later can no longer overwrite it); depth bias/slope are still cleared;
//   * the composite applies the depth compare again (layerDepth <= worldDepth + 0.001) and multiplies the
//     layer's colour by it;
//   * the v33 read-back stays for this one build so the log shows whether the recorded depth now lands in
//     front of the world at the pixels where the layer has colour.
//
// v37 (layer9): the compare in the composite shader kept every pixel in the field (the effects showed,
// and showed through walls and bodies). The depth test moves back into the layer's own pass, where the
// client's depth test is known to work: at the frame's first spell draw the world's depth is copied
// (StretchRect, outside a scene) from the client's bound depth surface into the layer's plain INTZ depth
// texture, and every layered draw tests LESSEQUAL against that snapshot with depth writes off. The
// composite is a plain additive copy again. The depth probe stays on the diagnostic frames: it reads both
// depth textures back (worldDepth, layerDepth) so the log shows what they hold and how many pixels the
// old compare would hide.

#define CINTERFACE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <d3d9.h>

#include "common.h"
#include "config.h"
#include "depth.h"
#include "spellabove.h"
#include "spelltex.h"
#include "spellgeo.h"
#include "spelllight.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <utility>
#include <vector>

// The client's own draw calls, straight to the functions the hooks replaced (comfyatmos.cpp).
HRESULT SpellAboveRawDrawPrim(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT startVertex, UINT primCount);
HRESULT SpellAboveRawDrawUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT primCount, const void* verts, UINT stride);
HRESULT SpellAboveRawDrawIdxPrim(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, INT baseVertex, UINT minIndex,
                                 UINT numVertices, UINT startIndex, UINT primCount);
HRESULT SpellAboveRawDrawIdxUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT minVertex, UINT numVertices,
                               UINT primCount, const void* indices, D3DFORMAT indexFmt, const void* verts, UINT stride);
HRESULT SpellAboveRawSetRT(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* surface);
HRESULT SpellAboveRawSetDS(IDirect3DDevice9* dev, IDirect3DSurface9* surface);
HRESULT SpellAboveRawStretchRect(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* srcRect,
                                 IDirect3DSurface9* dst, const RECT* dstRect, D3DTEXTUREFILTERTYPE filter);

namespace
{
    constexpr size_t kMaxDraws      = 256;             // track A: [spellabove] maxDraws clamps to this
    constexpr size_t kMaxModels     = 512;             // track B: [spellabove] maxModels clamps to this
    constexpr UINT   kMaxStride     = 512;
    constexpr int    kStages        = 4;
    constexpr UINT   kVsConsts      = 256;             // vs_3_0 float4 registers
    constexpr UINT   kMaxPsConsts   = 224;             // ps_3_0 float4 registers (ps_2_0 has 32)

    // The render states the shadow keeps: depth, blend, alpha test, cull, fog, stencil, colour writes,
    // lighting, points. The layer uses the client's own state as it is, so these are only read for the
    // additive test.
    const D3DRENDERSTATETYPE kRs[] = {
        D3DRS_ZENABLE, D3DRS_ZFUNC, D3DRS_ZWRITEENABLE, D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_DEPTHBIAS,
        D3DRS_ALPHATESTENABLE, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC, D3DRS_ALPHABLENDENABLE,
        D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP, D3DRS_SRCBLENDALPHA, D3DRS_DESTBLENDALPHA,
        D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_BLENDFACTOR, D3DRS_CULLMODE, D3DRS_FOGENABLE, D3DRS_FOGCOLOR,
        D3DRS_FOGTABLEMODE, D3DRS_FOGVERTEXMODE, D3DRS_FOGSTART, D3DRS_FOGEND, D3DRS_FOGDENSITY,
        D3DRS_RANGEFOGENABLE, D3DRS_STENCILENABLE, D3DRS_STENCILFUNC, D3DRS_STENCILREF, D3DRS_STENCILMASK,
        D3DRS_STENCILWRITEMASK, D3DRS_STENCILFAIL, D3DRS_STENCILZFAIL, D3DRS_STENCILPASS,
        D3DRS_TWOSIDEDSTENCILMODE, D3DRS_CCW_STENCILFUNC, D3DRS_CCW_STENCILFAIL, D3DRS_CCW_STENCILZFAIL,
        D3DRS_CCW_STENCILPASS, D3DRS_SCISSORTESTENABLE, D3DRS_COLORWRITEENABLE, D3DRS_SRGBWRITEENABLE,
        D3DRS_SHADEMODE, D3DRS_LIGHTING, D3DRS_AMBIENT, D3DRS_SPECULARENABLE, D3DRS_COLORVERTEX,
        D3DRS_NORMALIZENORMALS, D3DRS_LOCALVIEWER, D3DRS_TEXTUREFACTOR, D3DRS_DITHERENABLE, D3DRS_POINTSIZE,
        D3DRS_POINTSPRITEENABLE, D3DRS_POINTSCALEENABLE, D3DRS_POINTSCALE_A, D3DRS_POINTSCALE_B,
        D3DRS_POINTSCALE_C, D3DRS_MULTISAMPLEANTIALIAS, D3DRS_MULTISAMPLEMASK, D3DRS_ANTIALIASEDLINEENABLE,
        D3DRS_CLIPPING, D3DRS_LASTPIXEL, D3DRS_CLIPPLANEENABLE, D3DRS_WRAP0, D3DRS_WRAP1,
        D3DRS_WRAP2, D3DRS_WRAP3, D3DRS_INDEXEDVERTEXBLENDENABLE,
    };
    constexpr int kRsCount = static_cast<int>(sizeof(kRs) / sizeof(kRs[0]));

    const D3DTEXTURESTAGESTATETYPE kTss[] = {
        D3DTSS_COLOROP, D3DTSS_COLORARG0, D3DTSS_COLORARG1, D3DTSS_COLORARG2,
        D3DTSS_ALPHAOP, D3DTSS_ALPHAARG0, D3DTSS_ALPHAARG1, D3DTSS_ALPHAARG2,
        D3DTSS_RESULTARG, D3DTSS_TEXCOORDINDEX, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTSS_CONSTANT,
    };
    constexpr int kTssCount = static_cast<int>(sizeof(kTss) / sizeof(kTss[0]));

    const D3DSAMPLERSTATETYPE kSamp[] = {
        D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW, D3DSAMP_BORDERCOLOR, D3DSAMP_MAGFILTER,
        D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_MIPMAPLODBIAS, D3DSAMP_MAXMIPLEVEL,
        D3DSAMP_MAXANISOTROPY, D3DSAMP_SRGBTEXTURE,
    };
    constexpr int kSampCount = static_cast<int>(sizeof(kSamp) / sizeof(kSamp[0]));

    UINT VertsOf(D3DPRIMITIVETYPE prim, UINT primCount)
    {
        switch (prim)
        {
        case D3DPT_POINTLIST:     return primCount;
        case D3DPT_LINELIST:      return primCount * 2;
        case D3DPT_LINESTRIP:     return primCount + 1;
        case D3DPT_TRIANGLELIST:  return primCount * 3;
        case D3DPT_TRIANGLESTRIP:
        case D3DPT_TRIANGLEFAN:   return primCount + 2;
        default:                  return 0;
        }
    }

    template <typename T> void SafeRelease(T*& p)
    {
        if (p) { p->lpVtbl->Release(p); p = nullptr; }
    }

    struct DrawCall
    {
        bool           up = false, upIdx = false, indexed = false;
        D3DPRIMITIVETYPE prim = D3DPT_TRIANGLELIST;
        INT            baseVertex = 0;
        UINT           minIndex = 0, numVertices = 0, startIndex = 0, primCount = 0;
        UINT           startVertex = 0, vertexCount = 0;
        const void*    upVerts = nullptr;
        UINT           upStride = 0;
        const void*    upIndices = nullptr;
        D3DFORMAT      upIdxFmt = D3DFMT_INDEX16;
        UINT           upMinVertex = 0;
    };

    size_t                        g_ffCount = 0, g_modelCount = 0;   // per frame, one per track
    unsigned                      g_swallowed = 0;         // this frame: draws kept AND not forwarded (single)
    unsigned                      g_swallowWin = 0;        // the same, for the log window
    unsigned                      g_shResyncs = 0;         // shadow re-reads from the device (state block Apply etc.)
    bool                          g_nightDarkenedLast = false;   // last frame's LampGlowNightDarkened
    bool                          g_replaySeen = false;     // SpellAboveReplay ran since the last FrameBegin
    bool                          g_replayBroken = false;  // CreateStateBlock failed: never intercept, the layer can't compose
    unsigned                      g_invApply = 0, g_invMul = 0, g_invReset = 0, g_invOther = 0;


    IDirect3DStateBlock9* g_sb = nullptr;
    bool                  g_failed = false;
    bool                  g_loggedSbFail = false;

    // Per-frame diagnostics.
    unsigned long long g_frameNo = 0;
    unsigned long long g_bbFrame = ~0ull;
    UINT               g_bbW = 0, g_bbH = 0;
    unsigned           g_seen = 0, g_matched = 0, g_ffN = 0, g_modelN = 0, g_vsN = 0, g_upN = 0;
    unsigned           g_skipModel = 0, g_modelMiss = 0, g_skipBlend = 0, g_layerFail = 0;
    unsigned           g_layerResolveFail = 0;
    unsigned           g_capHit = 0, g_capHitModel = 0, g_frames = 0;
    unsigned long long g_replayCalls = 0, g_replayDark = 0, g_replayNoCaps = 0;
    double             g_capMs = 0.0, g_compositeMs = 0.0;
    unsigned           g_texCount[1024] = {};
    bool               g_texLogged[1024] = {};
    bool               g_missLogged[1024] = {};
    unsigned           g_missWin[1024] = {};      // v14: model misses in this 3 s window, by texture
    unsigned short     g_missWinNv[1024] = {};    // the first miss's draw nv / vb of that window
    unsigned short     g_missWinVb[1024] = {};
    bool               g_geoLogged[1024] = {};     // v16: geometry table entry seen (first hash logged)
    bool               g_geoKeptLogged[1024] = {}; // v16: geometry table entry kept as a model (first draw logged)
    unsigned           g_geoKept = 0, g_vbHashes = 0, g_vbLockFail = 0;
    double             g_lastLog = 0.0;

    // Pixel shader float constants the device keeps: 32 on ps_2_0, 224 on ps_2_x / ps_3_0. Read once.
    UINT PsConstCount(IDirect3DDevice9* dev)
    {
        static UINT n = 0;
        if (!n)
        {
            n = 32;
            D3DCAPS9 caps = {};
            if (SUCCEEDED(dev->lpVtbl->GetDeviceCaps(dev, &caps)) && caps.PixelShaderVersion > D3DPS_VERSION(2, 0))
                n = kMaxPsConsts;
        }
        return n;
    }

    // --- shadow of the device state (v19) ------------------------------------------------------------
    // comfyatmos.cpp's state hooks call the setters at the bottom of this file right before they forward
    // the call, so while `valid` this struct holds exactly what the device holds: classifying a draw reads
    // the state from memory (a memcpy) instead of asking the device for ~170 values per draw. Anything that
    // changes device state behind the hooks (a state block's Apply - the mod's own passes restore theirs
    // this way; MultiplyTransform; Reset) calls ShadowInvalidate, and the next capture re-reads the whole
    // state once with ShadowResync (a few hundred Get* calls once, not per draw).
    struct ShadowState
    {
        DWORD rs[kRsCount];
        DWORD tss[kStages][kTssCount];
        DWORD samp[kStages][kSampCount];
        D3DMATRIX world, view, proj, texXf[kStages];
        IDirect3DBaseTexture9* tex[kStages];
        IDirect3DVertexShader9* vs;
        IDirect3DPixelShader9* ps;
        IDirect3DVertexDeclaration9* decl;
        DWORD fvf;
        D3DLIGHT9 lights[8];
        BOOL lightOn[8];
        float vsConsts[kVsConsts * 4];
        float psConsts[kMaxPsConsts * 4];
        UINT psConstN;
        IDirect3DVertexBuffer9* vb;
        UINT vbOff, vbStride;
        IDirect3DIndexBuffer9* ib;
        D3DVIEWPORT9 vp;
        bool valid;
        // v20: read from the device only when a capture needs them (most captures are track A particles:
        // no shaders, no lighting), so a resync does not pay for 480 float4 of shader constants.
        bool vsConstValid, psConstValid, lightsValid;
    };
    ShadowState g_sh = {};
    int  g_rsSlot[256];
    int  g_tssSlot[33];
    int  g_sampSlot[12];
    bool g_slotsReady = false;

    void InitSlots()
    {
        if (g_slotsReady)
            return;
        g_slotsReady = true;
        for (int i = 0; i < 256; ++i) g_rsSlot[i] = -1;
        for (int i = 0; i < kRsCount; ++i)
        {
            const int v = static_cast<int>(kRs[i]);
            if (v >= 0 && v < 256)
                g_rsSlot[v] = i;
        }
        for (int i = 0; i < 33; ++i) g_tssSlot[i] = -1;
        for (int i = 0; i < kTssCount; ++i)
        {
            const int v = static_cast<int>(kTss[i]);
            if (v >= 0 && v < 33)
                g_tssSlot[v] = i;
        }
        for (int i = 0; i < 12; ++i) g_sampSlot[i] = -1;
        for (int i = 0; i < kSampCount; ++i)
        {
            const int v = static_cast<int>(kSamp[i]);
            if (v >= 0 && v < 12)
                g_sampSlot[v] = i;
        }
    }

    int RsSlotOf(D3DRENDERSTATETYPE st)
    {
        InitSlots();
        const int v = static_cast<int>(st);
        return (v >= 0 && v < 256) ? g_rsSlot[v] : -1;
    }

    template <class T> void ShadowRelease(T*& p)
    {
        if (p) { p->lpVtbl->Release(p); p = nullptr; }
    }

    // Takes a reference on v (the hooks' path: the caller keeps its own reference).
    template <class T> void ShadowAssign(T*& slot, T* v)
    {
        if (slot == v)
            return;
        if (v) v->lpVtbl->AddRef(v);
        if (slot) slot->lpVtbl->Release(slot);
        slot = v;
    }

    // Takes ownership of one reference on v (the resync path: Get* hands out a reference).
    template <class T> void ShadowTake(T*& slot, T* v)
    {
        if (slot == v)
        {
            if (v) v->lpVtbl->Release(v);
            return;
        }
        if (slot) slot->lpVtbl->Release(slot);
        slot = v;
    }

    void ShadowResync(IDirect3DDevice9* dev)
    {
        auto* d = dev->lpVtbl;
        InitSlots();
        for (int s = 0; s < kStages; ++s) ShadowRelease(g_sh.tex[s]);
        ShadowRelease(g_sh.vs);
        ShadowRelease(g_sh.ps);
        ShadowRelease(g_sh.decl);
        ShadowRelease(g_sh.vb);
        ShadowRelease(g_sh.ib);
        for (int i = 0; i < kRsCount; ++i)
        {
            DWORD v = 0;
            d->GetRenderState(dev, kRs[i], &v);
            g_sh.rs[i] = v;
        }
        for (int s = 0; s < kStages; ++s)
        {
            for (int k = 0; k < kTssCount; ++k)
            {
                DWORD v = 0;
                d->GetTextureStageState(dev, s, kTss[k], &v);
                g_sh.tss[s][k] = v;
            }
            for (int k = 0; k < kSampCount; ++k)
            {
                DWORD v = 0;
                d->GetSamplerState(dev, s, kSamp[k], &v);
                g_sh.samp[s][k] = v;
            }
            IDirect3DBaseTexture9* t = nullptr;
            if (SUCCEEDED(d->GetTexture(dev, s, &t)) && t)
                ShadowTake(g_sh.tex[s], t);
            else
                ShadowRelease(g_sh.tex[s]);
        }
        {
            IDirect3DVertexShader9* vs = nullptr;
            if (SUCCEEDED(d->GetVertexShader(dev, &vs)) && vs) ShadowTake(g_sh.vs, vs);
            else ShadowRelease(g_sh.vs);
            IDirect3DPixelShader9* ps = nullptr;
            if (SUCCEEDED(d->GetPixelShader(dev, &ps)) && ps) ShadowTake(g_sh.ps, ps);
            else ShadowRelease(g_sh.ps);
            DWORD fvf = 0;
            d->GetFVF(dev, &fvf);
            g_sh.fvf = fvf;
            IDirect3DVertexDeclaration9* decl = nullptr;
            if (SUCCEEDED(d->GetVertexDeclaration(dev, &decl)) && decl) ShadowTake(g_sh.decl, decl);
            else ShadowRelease(g_sh.decl);
        }
        d->GetTransform(dev, D3DTS_WORLD, &g_sh.world);
        d->GetTransform(dev, D3DTS_VIEW, &g_sh.view);
        d->GetTransform(dev, D3DTS_PROJECTION, &g_sh.proj);
        for (int s = 0; s < kStages; ++s)
            d->GetTransform(dev, static_cast<D3DTRANSFORMSTATETYPE>(D3DTS_TEXTURE0 + s), &g_sh.texXf[s]);
        for (int i = 0; i < 8; ++i)
        {
            std::memset(&g_sh.lights[i], 0, sizeof(D3DLIGHT9));
            g_sh.lightOn[i] = FALSE;
        }
        g_sh.lightsValid = false;   // read on the first capture that uses fixed-function lighting (v20)
        g_sh.vsConstValid = false;  // read on the first capture with a vertex shader (v20)
        g_sh.psConstValid = false;  // read on the first capture with a pixel shader (v20)
        g_sh.psConstN = PsConstCount(dev);
        std::memset(g_sh.psConsts, 0, sizeof(g_sh.psConsts));
        std::memset(g_sh.vsConsts, 0, sizeof(g_sh.vsConsts));
        {
            IDirect3DVertexBuffer9* vb = nullptr;
            UINT off = 0, stride = 0;
            if (SUCCEEDED(d->GetStreamSource(dev, 0, &vb, &off, &stride)) && vb)
            {
                ShadowTake(g_sh.vb, vb);
                g_sh.vbOff = off;
                g_sh.vbStride = stride;
            }
            else
            {
                ShadowRelease(g_sh.vb);
                g_sh.vbOff = g_sh.vbStride = 0;
            }
            IDirect3DIndexBuffer9* ib = nullptr;
            if (SUCCEEDED(d->GetIndices(dev, &ib)) && ib) ShadowTake(g_sh.ib, ib);
            else ShadowRelease(g_sh.ib);
        }
        if (FAILED(d->GetViewport(dev, &g_sh.vp)))
            std::memset(&g_sh.vp, 0, sizeof(g_sh.vp));
        g_sh.valid = true;
        ++g_shResyncs;
    }

    // v20: lazy parts of the shadow, read from the device only when a capture needs them.
    void ShadowEnsureVSConst(IDirect3DDevice9* dev)
    {
        if (g_sh.vsConstValid)
            return;
        std::memset(g_sh.vsConsts, 0, sizeof(g_sh.vsConsts));
        dev->lpVtbl->GetVertexShaderConstantF(dev, 0, g_sh.vsConsts, kVsConsts);
        g_sh.vsConstValid = true;
    }

    void ShadowEnsurePSConst(IDirect3DDevice9* dev)
    {
        if (g_sh.psConstValid)
            return;
        std::memset(g_sh.psConsts, 0, sizeof(g_sh.psConsts));
        dev->lpVtbl->GetPixelShaderConstantF(dev, 0, g_sh.psConsts, g_sh.psConstN);
        g_sh.psConstValid = true;
    }

    void ShadowEnsureLights(IDirect3DDevice9* dev)
    {
        if (g_sh.lightsValid)
            return;
        for (int i = 0; i < 8; ++i)
        {
            std::memset(&g_sh.lights[i], 0, sizeof(D3DLIGHT9));
            dev->lpVtbl->GetLight(dev, i, &g_sh.lights[i]);
            g_sh.lightOn[i] = FALSE;
            dev->lpVtbl->GetLightEnable(dev, i, &g_sh.lightOn[i]);
        }
        g_sh.lightsValid = true;
    }

    void ShadowReset()
    {
        for (int s = 0; s < kStages; ++s) ShadowRelease(g_sh.tex[s]);
        ShadowRelease(g_sh.vs);
        ShadowRelease(g_sh.ps);
        ShadowRelease(g_sh.decl);
        ShadowRelease(g_sh.vb);
        ShadowRelease(g_sh.ib);
        std::memset(&g_sh, 0, sizeof(g_sh));
    }

    size_t MaxDraws()
    {
        return g_cfg.spellabove.maxDraws < 1 ? 1u
             : g_cfg.spellabove.maxDraws > static_cast<int>(kMaxDraws) ? kMaxDraws
             : static_cast<size_t>(g_cfg.spellabove.maxDraws);
    }

    size_t MaxModels()
    {
        return g_cfg.spellabove.maxModels < 1 ? 1u
             : g_cfg.spellabove.maxModels > static_cast<int>(kMaxModels) ? kMaxModels
             : static_cast<size_t>(g_cfg.spellabove.maxModels);
    }

    // v16: model geometry identity. The bound vertex buffer of a model draw holds the model's own vertex
    // array (the client loads it from the M2 and never rewrites it), so its positions identify the model
    // whatever picture the client has put in its texture object (v13/v14: the same texture object is
    // reused for another BLP of the same size and format, which broke every texture-hash match).
    // Fingerprints: spellgeo.cpp (FNV-1a 64 over the first 12 bytes of every vertex, stride from the
    // stream source). One read-only Lock per vertex buffer object, cached on an id stamped into the
    // buffer (SetPrivateData), like the texture cache.
    const GUID kVbIdGuid = { 0x6f1d2c4b, 0x3b57, 0x4e0a, { 0x9c, 0x2d, 0x51, 0xa8, 0x77, 0x34, 0x0e, 0x62 } };
    unsigned long long g_nextVbId = 1;
    struct VbGeo { unsigned long long hash; unsigned verts; int geo; };
    std::unordered_map<unsigned long long, VbGeo> g_vbGeo;

    unsigned long long ResourceKey(void* res)
    {
        auto* r = reinterpret_cast<IDirect3DResource9*>(res);
        unsigned long long id = 0;
        DWORD size = sizeof(id);
        if (SUCCEEDED(r->lpVtbl->GetPrivateData(r, kVbIdGuid, &id, &size)) && size == sizeof(id) && id)
            return id;
        id = g_nextVbId++;
        if (FAILED(r->lpVtbl->SetPrivateData(r, kVbIdGuid, &id, sizeof(id), 0)))
            return 0x8000000000000000ULL | static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(res));
        return id;
    }

    unsigned long long VbObjectKey(IDirect3DVertexBuffer9* vb)
    {
        return ResourceKey(vb);
    }

    int GeoOfVB(IDirect3DVertexBuffer9* vb, unsigned verts, unsigned stride, unsigned long long* outHash = nullptr)
    {
        if (outHash)
            *outHash = 0;
        if (!vb || !verts || stride < 12)
            return -1;
        const unsigned long long key = VbObjectKey(vb);
        // One entry per (buffer, vertex count): a buffer drawn at several vertex counts (the login scene's
        // models share one, and a fixed-function buffer has a count per draw) used to miss the single-entry
        // cache every time and lock the buffer again each draw, which cost the game its frame rate (v2).
        const unsigned long long ck = key * 1099511628211ULL ^ static_cast<unsigned long long>(verts);
        auto it = g_vbGeo.find(ck);
        if (it != g_vbGeo.end() && it->second.verts == verts)
        {
            if (outHash)
                *outHash = it->second.hash;
            return it->second.geo;
        }
        void* p = nullptr;
        // v9: lock the exact range with plain D3DLOCK_READONLY, the call lamps.cpp uses on the client's
        // buffers (which works). The whole-buffer lock with D3DLOCK_NOSYSLOCK this used to make failed on
        // every spell model in the v8 test (30 s stats: "vb 8501 geo hits 0", so no model rule ever hit).
        if (FAILED(vb->lpVtbl->Lock(vb, 0, verts * stride, &p, D3DLOCK_READONLY)) || !p)
        {
            ++g_vbLockFail;
            return -1;
        }
        unsigned long long h = 0xcbf29ce484222325ULL;
        const unsigned char* b = static_cast<const unsigned char*>(p);
        for (unsigned i = 0; i < verts; ++i)
        {
            const unsigned char* q = b + static_cast<size_t>(i) * stride;
            for (int k = 0; k < 12; ++k)
            {
                h ^= q[k];
                h *= 0x100000001b3ULL;
            }
        }
        vb->lpVtbl->Unlock(vb);
        ++g_vbHashes;
        const int geo = SpellGeoFind(h, verts);
        if (outHash)
            *outHash = h;
        if (g_vbGeo.size() > 8000)
            g_vbGeo.clear();
        g_vbGeo[ck] = { h, verts, geo };
        if (geo >= 0 && geo < 1024 && !g_geoLogged[geo])
        {
            g_geoLogged[geo] = true;
            Log("spellabove: geometry %s: vb %u verts, stride %u, hash 0x%016llX, def %d", SpellGeoName(geo), verts,
                stride, h, SpellGeoDefOf(geo));
        }
        return geo;
    }

    bool WorldView(IDirect3DDevice9* dev, D3DVIEWPORT9& vp)
    {
        vp = g_sh.vp;   // from the shadow: no GetViewport per draw (v19)
        if (g_bbFrame != g_frameNo)
        {
            g_bbFrame = g_frameNo;
            g_bbW = g_bbH = 0;
            IDirect3DSurface9* rt = nullptr;
            if (SUCCEEDED(dev->lpVtbl->GetRenderTarget(dev, 0, &rt)) && rt)
            {
                D3DSURFACE_DESC d = {};
                if (SUCCEEDED(rt->lpVtbl->GetDesc(rt, &d)))
                {
                    g_bbW = d.Width;
                    g_bbH = d.Height;
                }
                rt->lpVtbl->Release(rt);
            }
        }
        if (g_bbW && (vp.Width * 2 < g_bbW || vp.Height * 2 < g_bbH))
            return false;
        return vp.Width > 0 && vp.Height > 0;
    }

    // --- what the table misses ([spellabove] probe != 0) -----------------------------------------------
    // A blended world draw whose texture is not in spelltex (or whose vertex count the spell views reject)
    // is logged once per texture: the hash SpellTexIndex would compute, the texture's average colour and the
    // draw's state. A spell effect the table lacks (a channel beam, say) shows up here by its hash and can
    // be added to the table. Off unless probe is on; at most kUnkMax lines per session.
    struct UnknownTex
    {
        unsigned long long key;   // the texture object's id, not its address (addresses are recycled)
        UINT   w, h;
        DWORD  fmt;
    };
    std::vector<UnknownTex>         g_unkSeen;
    std::vector<unsigned long long> g_unkLogged;
    unsigned                        g_unkLines = 0;
    const unsigned                  kUnkMax = 160;

    unsigned long long HashTopMip(IDirect3DTexture9* t, UINT w, UINT h, DWORD fmt, unsigned& ar, unsigned& ag, unsigned& ab)
    {
        ar = ag = ab = 0;
        D3DLOCKED_RECT lr = {};
        if (FAILED(t->lpVtbl->LockRect(t, 0, &lr, nullptr, D3DLOCK_READONLY)) || !lr.pBits)
            return 0;
        unsigned long long hv = 0xcbf29ce484222325ULL;
        const unsigned fk = fmt == D3DFMT_DXT1 ? 0u : (fmt == D3DFMT_DXT3 ? 1u : (fmt == D3DFMT_DXT5 ? 7u : 0xFFu));
        unsigned long long r = 0, g = 0, b = 0, n = 0;
        if (fk != 0xFFu && (w % 4) == 0 && (h % 4) == 0 && w >= 4 && h >= 4)
        {
            const unsigned blocks = fk == 0 ? 8u : 16u;
            const unsigned rowBytes = (w / 4) * blocks, rows = h / 4;
            for (unsigned y = 0; y < rows; ++y)
            {
                const unsigned char* p = static_cast<const unsigned char*>(lr.pBits) + y * lr.Pitch;
                for (unsigned x = 0; x < rowBytes; ++x)
                {
                    hv ^= p[x];
                    hv *= 0x100000001b3ULL;
                }
                for (unsigned x = 0; x < w / 4; ++x)
                {
                    const unsigned char* blk = p + x * blocks;
                    const unsigned c0 = blk[0] | (blk[1] << 8), c1 = blk[2] | (blk[3] << 8);
                    r += (((c0 >> 11) & 0x1F) + ((c1 >> 11) & 0x1F)) * 8;
                    g += (((c0 >> 5) & 0x3F) + ((c1 >> 5) & 0x3F)) * 4;
                    b += ((c0 & 0x1F) + (c1 & 0x1F)) * 8;
                    n += 2;
                }
            }
        }
        else
        {
            hv = 0;   // not a DXT texture: no table hash, only its average colour
            for (unsigned y = 0; y < h; ++y)
            {
                const unsigned char* p = static_cast<const unsigned char*>(lr.pBits) + y * lr.Pitch;
                for (unsigned x = 0; x < w; ++x)
                {
                    const unsigned char* q = p + x * 4;
                    b += q[0]; g += q[1]; r += q[2];
                }
            }
            n = static_cast<unsigned long long>(w) * h;
        }
        t->lpVtbl->UnlockRect(t, 0);
        if (n) { ar = static_cast<unsigned>(r / n); ag = static_cast<unsigned>(g / n); ab = static_cast<unsigned>(b / n); }
        return hv;
    }

    void NoteUnknown(IDirect3DDevice9* dev, const DrawCall& c, IDirect3DBaseTexture9* tex, IDirect3DVertexShader9* vs,
                     unsigned drawVerts, unsigned vbVerts)
    {
        if (!g_cfg.spellabove.probe || g_unkLines >= kUnkMax || !tex)
            return;
        if (tex->lpVtbl->GetType(tex) != D3DRTYPE_TEXTURE)
            return;
        auto* d = dev->lpVtbl;
        DWORD blend = 0, src = 0, dst = 0, atest = 0, zwrite = 0, fog = 0, zen = 0;
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return;
        const unsigned long long key = SpellTexObjectKey(tex);
        if (!key)
            return;
        for (const UnknownTex& u : g_unkSeen)
            if (u.key == key)
                return;
        auto* t = reinterpret_cast<IDirect3DTexture9*>(tex);
        D3DSURFACE_DESC sd = {};
        if (FAILED(t->lpVtbl->GetLevelDesc(t, 0, &sd)))
            return;
        g_unkSeen.push_back({ key, sd.Width, sd.Height, static_cast<DWORD>(sd.Format) });
        unsigned ar = 0, ag = 0, ab = 0;
        const unsigned long long hv = HashTopMip(t, sd.Width, sd.Height, sd.Format, ar, ag, ab);
        if (hv)
        {
            for (unsigned long long h : g_unkLogged)
                if (h == hv)
                    return;
            g_unkLogged.push_back(hv);
        }
        d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        d->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &atest);
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        d->GetRenderState(dev, D3DRS_FOGENABLE, &fog);
        d->GetRenderState(dev, D3DRS_ZENABLE, &zen);
        IDirect3DPixelShader9* ps = nullptr;
        d->GetPixelShader(dev, &ps);
        DWORD fvf = 0;
        d->GetFVF(dev, &fvf);
        ++g_unkLines;
        Log("spellabove: unknown tex 0x%016llX %ux%u fmt %u avg %u,%u,%u: %s nv %u vb %u prim %d pc %u, fvf 0x%X vs %p ps %p, blend %u/%u atest %u zwrite %u zen %u fog %u",
            hv, sd.Width, sd.Height, static_cast<unsigned>(sd.Format), ar, ag, ab,
            c.up ? (c.upIdx ? "DrawIndexedUP" : "DrawUP") : (c.indexed ? "DrawIndexed" : "Draw"),
            drawVerts, vbVerts, static_cast<int>(c.prim), c.primCount, fvf, vs, ps, src, dst, atest, zwrite, zen, fog);
        if (ps) ps->lpVtbl->Release(ps);
    }

    // The layer target matches the render target the world draws into in size and format; it is always a
    // PLAIN target (v28), with a plain INTZ depth of its own (EnsureLayer): the client's multisampled INTZ
    // depth rejected the client's draws into a multisampled layer (v26), and a plain target with its own
    // plain depth is the ordinary case. A new target shape (a device Reset, or Full Screen Glow's off-screen
    // world target) makes a new layer.
    bool EnsureStateBlock(IDirect3DDevice9* dev)
    {
        if (g_sb)
            return true;
        if (FAILED(dev->lpVtbl->CreateStateBlock(dev, D3DSBT_ALL, &g_sb)) || !g_sb)
        {
            g_sb = nullptr;
            g_replayBroken = true;
            if (!g_loggedSbFail)
            {
                g_loggedSbFail = true;
                Log("spellabove: could not create a state block: spell effects stay under the night layer");
            }
            return false;
        }
        g_replayBroken = false;
        return true;
    }

    // --- the spell layer (v36, occlusion restored in layer8) ------------------------------------------
    // A matched additive spell draw is rasterised once, right now, into an off-screen PLAIN layer (the
    // world target's size and format, no MSAA) with the client's own state, streams and indices (so its
    // vertices are the live ones, nothing is locked, copied or replayed). The layer has its own plain INTZ
    // depth surface, bound in place of the client's depth and cleared to 1.0 on the frame's first spell
    // draw; the draw tests and writes that depth (LESSEQUAL, ZWRITE on, no bias), so the nearest fragment
    // of the effects keeps each pixel's depth, and the colour is written as before. The client's own
    // (multisampled) depth surface is never used for the layer: the depth test against it rejected every
    // fragment of the layer on ordinary frames (layer4f..layer7). In FireRays, after the night's darkness,
    // the shadow, the fog, the lamps, the rays and the saturation, the layer is copied to its texture and
    // added over the whole screen with ONE/ONE blending by a shader that compares the recorded depth with
    // the world's resolved depth texture (depth.cpp): pixels behind a wall or a body are hidden, the rest
    // keep their daytime brightness.
    IDirect3DSurface9* g_layerSurf = nullptr;    // the layer target: plain, the world target's size and format
    IDirect3DTexture9* g_layerDepthTex = nullptr; // the effects' own depth (INTZ, plain): the layer draws write it
    IDirect3DSurface9* g_layerDepthSurf = nullptr;
    IDirect3DTexture9* g_resolveTex = nullptr;   // the resolved layer, sampled by the composite quad
    IDirect3DSurface9* g_resolveSurf = nullptr;
    UINT               g_layerW = 0, g_layerH = 0;
    D3DFORMAT          g_layerFmt = D3DFMT_UNKNOWN;
    D3DMULTISAMPLE_TYPE g_layerMs = D3DMULTISAMPLE_NONE;
    DWORD              g_layerQ = 0;
    bool               g_layerUsed = false;
    bool               g_layerCleared = false;
    bool               g_layerSnapOk = false;   // this frame's layer depth holds the world's depth (snapshot)
    bool               g_loggedSnap = false;
    bool               g_loggedSnapFail = false;
    bool               g_loggedComp = false;
    bool               g_loggedLayerErr = false;
    bool               g_loggedBlendSkip = false;
    unsigned           g_composites = 0, g_captureFail = 0;

    IDirect3DPixelShader9*  g_compPs = nullptr;
    bool                    g_compTried = false;
    bool                    g_compOk = false;
    IDirect3DPixelShader9*  g_probePs = nullptr;
    bool                    g_probeTried = false;
    bool                    g_probeOk = false;

    struct QuadVertex { float x, y, z, rhw, u, v; };

    // The layer's draws are depth-tested against the world's own depth (snapshotted into the layer's depth
    // texture at the frame's first spell draw, see CaptureDraw), so the layer already holds only the effects
    // the world does not hide: the composite is a plain additive copy of the layer.
    const char kCompPsHlsl[] = R"HLSL(
sampler2D s0 : register(s0);   // the spell layer's colour (already depth-tested against the world)
float4 gS : register(c0);      // x: share of the layer kept (0..1): [night] keepSpells
float4 main(float2 uv : TEXCOORD0) : COLOR
{
    float4 c = tex2D(s0, uv);
    return float4(c.rgb * gS.x, 0.0);
}
)HLSL";

    // Diagnostic only: reads the two depth textures back through a quad so the log can say what they hold.
    const char kProbePsHlsl[] = R"HLSL(
sampler2D s1 : register(s1);   // the layer's depth (world depth snapshot, or cleared to 1.0)
sampler2D s2 : register(s2);   // the world's resolved depth (or the layer's when absent)
float4 gS : register(c0);      // y: depth epsilon
float4 main(float2 uv : TEXCOORD0) : COLOR
{
    float ld = tex2D(s1, uv).r;
    float wd = tex2D(s2, uv).r;
    float vis = (ld <= wd + gS.y) ? 1.0 : 0.0;
    return float4(wd, ld, vis, 1.0);
}
)HLSL";

    OgBlob* CompileShader(const char* src, const char* name, const char* profile)
    {
        auto compile = reinterpret_cast<PFN_D3DCompile>(CompilerProc("D3DCompile"));
        if (!compile)
            return nullptr;
        OgBlob* code = nullptr;
        OgBlob* errs = nullptr;
        const HRESULT hr = compile(src, strlen(src), name, nullptr, nullptr, "main", profile, 0, 0, &code, &errs);
        if (FAILED(hr) || !code)
        {
            Log("spellabove: %s failed to compile hr=0x%08X: %s", name, hr,
                errs ? static_cast<const char*>(errs->lpVtbl->GetBufferPointer(errs)) : "(no message)");
            if (code) code->lpVtbl->Release(code);
            code = nullptr;
        }
        if (errs) errs->lpVtbl->Release(errs);
        return code;
    }

    bool EnsureCompositeShaders(IDirect3DDevice9* dev)
    {
        if (g_compTried)
            return g_compOk;
        g_compTried = true;
        auto* d = dev->lpVtbl;
        if (OgBlob* code = CompileShader(kCompPsHlsl, "spellabove_comp_ps", "ps_3_0"))
        {
            if (FAILED(d->CreatePixelShader(dev, static_cast<const DWORD*>(code->lpVtbl->GetBufferPointer(code)), &g_compPs)))
                g_compPs = nullptr;
            code->lpVtbl->Release(code);
        }
        g_compOk = g_compPs != nullptr;
        Log("spellabove: composite shader %s (ps %p)", g_compOk ? "compiled" : "FAILED", g_compPs);
        return g_compOk;
    }

    bool EnsureProbeShader(IDirect3DDevice9* dev)
    {
        if (g_probeTried)
            return g_probeOk;
        g_probeTried = true;
        auto* d = dev->lpVtbl;
        if (OgBlob* code = CompileShader(kProbePsHlsl, "spellabove_probe_ps", "ps_3_0"))
        {
            if (FAILED(d->CreatePixelShader(dev, static_cast<const DWORD*>(code->lpVtbl->GetBufferPointer(code)), &g_probePs)))
                g_probePs = nullptr;
            code->lpVtbl->Release(code);
        }
        g_probeOk = g_probePs != nullptr;
        Log("spellabove: probe shader %s (ps %p)", g_probeOk ? "compiled" : "FAILED", g_probePs);
        return g_probeOk;
    }

    // One-time diagnostic (the first composite only): how many pixels of the resolved layer are not black.
    unsigned g_diagLayerPx = 0;
    bool g_diagLayerDone = false;
    void DiagLayerOnce(IDirect3DDevice9* dev)
    {
        if (g_diagLayerDone || !g_resolveSurf)
            return;
        g_diagLayerDone = true;
        D3DSURFACE_DESC d = {};
        if (FAILED(g_resolveSurf->lpVtbl->GetDesc(g_resolveSurf, &d)) || !d.Width || !d.Height)
            return;
        auto* dv = dev->lpVtbl;
        IDirect3DSurface9* rt = nullptr;
        IDirect3DSurface9* sys = nullptr;
        if (FAILED(dv->CreateRenderTarget(dev, d.Width, d.Height, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr)) || !rt)
            return;
        if (FAILED(dv->CreateOffscreenPlainSurface(dev, d.Width, d.Height, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) || !sys)
        {
            rt->lpVtbl->Release(rt);
            return;
        }
        if (SUCCEEDED(dv->StretchRect(dev, g_resolveSurf, nullptr, rt, nullptr, D3DTEXF_NONE)) &&
            SUCCEEDED(dv->GetRenderTargetData(dev, rt, sys)))
        {
            D3DLOCKED_RECT lr = {};
            if (SUCCEEDED(sys->lpVtbl->LockRect(sys, &lr, nullptr, D3DLOCK_READONLY)))
            {
                unsigned nz = 0;
                for (unsigned y = 0; y < d.Height; ++y)
                {
                    const DWORD* row = reinterpret_cast<const DWORD*>(static_cast<const char*>(lr.pBits) + y * lr.Pitch);
                    for (unsigned x = 0; x < d.Width; ++x)
                    {
                        const DWORD px = row[x];
                        if (((px >> 16) & 0xFF) | ((px >> 8) & 0xFF) | (px & 0xFF))
                            ++nz;
                    }
                }
                g_diagLayerPx = nz;
                sys->lpVtbl->UnlockRect(sys);
            }
        }
        sys->lpVtbl->Release(sys);
        rt->lpVtbl->Release(rt);
    }

    // Diagnostic (first composite and one ~3 s later): measure the composite on the GPU. The resolved
    // layer is read back once, and the render target is read back before and after the quad, so the log
    // says whether the layer has pixels and whether the quad changed the target.
    IDirect3DSurface9* g_dgnA = nullptr;
    IDirect3DSurface9* g_dgnB = nullptr;
    IDirect3DSurface9* g_dgnSA = nullptr;
    IDirect3DSurface9* g_dgnSB = nullptr;
    UINT g_dgnW = 0, g_dgnH = 0;
    unsigned g_dgnN = 0;
    double g_dgnLast = 0.0;
    bool g_dgnCaptureLogged = false;  // the capture diagnostic was written once
    bool DgnDue()
    {
        const double now = Now();
        return g_dgnN < 12 && (g_dgnN == 0 || (g_dgnLast > 0.0 && now - g_dgnLast >= 5.0));
    }
    bool DgnTargets(IDirect3DDevice9* dev, UINT w, UINT h)
    {
        if (g_dgnA && g_dgnW == w && g_dgnH == h)
            return true;
        SafeRelease(g_dgnA); SafeRelease(g_dgnB); SafeRelease(g_dgnSA); SafeRelease(g_dgnSB);
        g_dgnW = g_dgnH = 0;
        auto* dv = dev->lpVtbl;
        bool ok = SUCCEEDED(dv->CreateRenderTarget(dev, w, h, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_dgnA, nullptr)) && g_dgnA &&
                  SUCCEEDED(dv->CreateRenderTarget(dev, w, h, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_dgnB, nullptr)) && g_dgnB &&
                  SUCCEEDED(dv->CreateOffscreenPlainSurface(dev, w, h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &g_dgnSA, nullptr)) && g_dgnSA &&
                  SUCCEEDED(dv->CreateOffscreenPlainSurface(dev, w, h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &g_dgnSB, nullptr)) && g_dgnSB;
        if (!ok)
        {
            SafeRelease(g_dgnA); SafeRelease(g_dgnB); SafeRelease(g_dgnSA); SafeRelease(g_dgnSB);
            return false;
        }
        g_dgnW = w;
        g_dgnH = h;
        return true;
    }

    bool EnsureLayer(IDirect3DDevice9* dev)
    {
        IDirect3DSurface9* rt = nullptr;
        if (FAILED(dev->lpVtbl->GetRenderTarget(dev, 0, &rt)) || !rt)
            return false;
        D3DSURFACE_DESC desc = {};
        const HRESULT hrDesc = rt->lpVtbl->GetDesc(rt, &desc);
        rt->lpVtbl->Release(rt);
        if (FAILED(hrDesc))
            return false;
        if (g_layerSurf && g_layerDepthTex && g_layerDepthSurf && g_resolveTex && g_resolveSurf &&
            g_layerW == desc.Width && g_layerH == desc.Height && g_layerFmt == desc.Format)
            return true;
        SafeRelease(g_layerSurf);
        SafeRelease(g_layerDepthSurf);
        SafeRelease(g_layerDepthTex);
        SafeRelease(g_resolveSurf);
        SafeRelease(g_resolveTex);
        g_layerW = g_layerH = 0;
        g_layerFmt = D3DFMT_UNKNOWN;
        g_layerMs = D3DMULTISAMPLE_NONE;
        g_layerQ = 0;
        auto* d = dev->lpVtbl;
        // The layer is PLAIN (no MSAA): its own depth texture is then sampleable as it is (INTZ, as depth.cpp
        // uses it), with no resolve, and the composite compares that depth against the world's depth. The
        // multisampled layer sharing the client's multisampled depth was the approach that never worked
        // (v24-v27: the client's draws wrote nothing into it; layer4f..layer7: the depth test against the
        // client's depth rejected every fragment of the layer on ordinary frames).
        HRESULT hr = d->CreateRenderTarget(dev, desc.Width, desc.Height, desc.Format, D3DMULTISAMPLE_NONE, 0,
                                           FALSE, &g_layerSurf, nullptr);
        if (SUCCEEDED(hr) && g_layerSurf)
            hr = d->CreateTexture(dev, desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, desc.Format,
                                  D3DPOOL_DEFAULT, &g_resolveTex, nullptr);
        if (SUCCEEDED(hr) && g_resolveTex)
            hr = g_resolveTex->lpVtbl->GetSurfaceLevel(g_resolveTex, 0, &g_resolveSurf);
        if (SUCCEEDED(hr))
        {
            const D3DFORMAT intz = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));
            hr = d->CreateTexture(dev, desc.Width, desc.Height, 1, D3DUSAGE_DEPTHSTENCIL, intz, D3DPOOL_DEFAULT,
                                  &g_layerDepthTex, nullptr);
            if (SUCCEEDED(hr) && g_layerDepthTex)
                hr = g_layerDepthTex->lpVtbl->GetSurfaceLevel(g_layerDepthTex, 0, &g_layerDepthSurf);
        }
        if (FAILED(hr) || !g_layerSurf || !g_resolveTex || !g_resolveSurf || !g_layerDepthTex || !g_layerDepthSurf)
        {
            SafeRelease(g_layerSurf);
            SafeRelease(g_layerDepthSurf);
            SafeRelease(g_layerDepthTex);
            SafeRelease(g_resolveSurf);
            SafeRelease(g_resolveTex);
            if (!g_loggedLayerErr)
            {
                g_loggedLayerErr = true;
                Log("spellabove: no spell layer for %ux%u fmt %u (hr=0x%08X): effects stay as the client drew them",
                    desc.Width, desc.Height, static_cast<unsigned>(desc.Format), hr);
            }
            return false;
        }
        g_layerW = desc.Width;
        g_layerH = desc.Height;
        g_layerFmt = desc.Format;
        g_layerMs = D3DMULTISAMPLE_NONE;
        g_layerQ = 0;
        g_layerCleared = false;
        Log("spellabove: spell layer %ux%u format %u (plain) with its own INTZ depth", g_layerW, g_layerH,
            static_cast<unsigned>(g_layerFmt));
        return true;
    }

    bool CaptureDraw(IDirect3DDevice9* dev, const DrawCall& c)
    {
        ++g_seen;
        // Spells are layered at day too now: the sun shadows, the fog and the grade would otherwise dim
        // them in shade just as Night Darkness dimmed them at night.
        if (g_replayBroken)
            return false;
        if (g_ffCount >= MaxDraws() && g_modelCount >= MaxModels())
            return false;
        const double t0 = g_cfg.spellabove.log ? Now() : 0.0;
        auto* d = dev->lpVtbl;
        if (!g_sh.valid)
            ShadowResync(dev);
        D3DVIEWPORT9 vp = {};
        if (!WorldView(dev, vp))
            return false;

        // The pipeline state comes from the shadow (kept by comfyatmos.cpp's state hooks), not from ~170
        // Get* calls on the device. Every pointer taken out of it is AddRef'd and released on return.
        IDirect3DVertexShader9* vs = g_sh.vs;
        if (vs) vs->lpVtbl->AddRef(vs);
        IDirect3DPixelShader9* ps = g_sh.ps;
        if (ps) ps->lpVtbl->AddRef(ps);
        IDirect3DBaseTexture9* tex = g_sh.tex[0];
        if (tex) tex->lpVtbl->AddRef(tex);
        struct Refs
        {
            IDirect3DVertexShader9* vs;
            IDirect3DPixelShader9* ps;
            IDirect3DBaseTexture9* tex;
            ~Refs()
            {
                if (vs) vs->lpVtbl->Release(vs);
                if (ps) ps->lpVtbl->Release(ps);
                if (tex) tex->lpVtbl->Release(tex);
            }
        } refs = { vs, ps, tex };
        (void)refs;
        if (!tex)
            return false;

        // Vertex counts of the draw and of its vertex buffer, for the model (shader draw) match; v16: the
        // vertex buffer's geometry fingerprint names a spell model on its own.
        unsigned vbVerts = 0;
        int geo = -1;
        const unsigned drawVerts = c.up ? (c.upIdx ? c.numVertices : c.vertexCount)
                                        : (c.indexed ? c.numVertices : c.vertexCount);
        if (vs && !c.up && g_sh.vb)
        {
            IDirect3DVertexBuffer9* vb = g_sh.vb;   // borrowed from the shadow
            const UINT stride = g_sh.vbStride;
            D3DVERTEXBUFFER_DESC vd = {};
            if (stride && SUCCEEDED(vb->lpVtbl->GetDesc(vb, &vd)))
                vbVerts = vd.Size / stride;
            if (vbVerts)
                geo = GeoOfVB(vb, vbVerts, stride);
        }
        int ti = SpellTexIndex(tex);
        if (ti < 0 && geo < 0)
        {
            if (ti == -1)   // -2: deferred (budget/busy), not a texture the table lacks
                NoteUnknown(dev, c, tex, vs, drawVerts, vbVerts);
            return false;
        }

        const bool shaderDraw = (vs != nullptr) || (ps != nullptr);
        bool model = false;
        if (shaderDraw)
        {
            // Track B: a model (M2 view). Its vertex count (or its vertex buffer's) must be one of the
            // spell views that use this texture, as spell light did before it.
            if (!g_cfg.spellabove.models)
            {
                ++g_skipModel;
                return false;
            }
            if (geo >= 0)
            {
                // v16: the vertex buffer's geometry names a spell model: kept on the geometry alone,
                // whatever texture the client has put in the texture object (a stale texture hash, or a
                // texture not in the table at all, no longer takes the model out).
                ++g_geoKept;
            }
            else
            {
                // Fallback (the draw has no vertex buffer we could fingerprint, e.g. a pixel-shader-only
                // draw, or the buffer is not the M2 layout): texture hash + vertex count, as before.
                if (ti < 0)
                    return false;
                bool vbOk = vs && !c.up && SpellTexVertsMatch(ti, vbVerts);
                bool nvOk = drawVerts > 0 && SpellTexVertsMatch(ti, drawVerts);
                if (!vbOk && !nvOk)
                {
                    // v15: the texture object may have been reused for another picture since the cache saw
                    // it (the client rewrites a texture in place). Hash it again; if it now names another
                    // spell texture, take that one. -1: the object holds a texture that is no spell texture.
                    const int ti2 = SpellTexRecheck(tex);
                    if (ti2 == -1)
                        return false;
                    if (ti2 >= 0 && ti2 != ti)
                    {
                        ti = ti2;
                        vbOk = vs && !c.up && SpellTexVertsMatch(ti, vbVerts);
                        nvOk = drawVerts > 0 && SpellTexVertsMatch(ti, drawVerts);
                    }
                }
                if (!vbOk && !nvOk)
                {
                    ++g_modelMiss;
                    if (ti < 1024)
                    {
                        if (!g_missWin[ti])
                        {
                            g_missWinNv[ti] = static_cast<unsigned short>(drawVerts > 65535 ? 65535 : drawVerts);
                            g_missWinVb[ti] = static_cast<unsigned short>(vbVerts > 65535 ? 65535 : vbVerts);
                        }
                        ++g_missWin[ti];
                        if (!g_missLogged[ti])
                        {
                            g_missLogged[ti] = true;
                            Log("spellabove: model miss %s: draw nv %u vb %u, prim %d pc %u, vs %p ps %p",
                                SpellTexName(ti), drawVerts, vbVerts, static_cast<int>(c.prim), c.primCount, vs, ps);
                        }
                    }
                    return false;
                }
            }
            if (g_modelCount >= MaxModels())
            {
                ++g_capHitModel;
                return false;
            }
            model = true;
        }
        else
        {
            // Track A: fixed-function particles, ground fields and ribbons, on the texture alone.
            if (!g_cfg.spellabove.ff)
                return false;
            if (g_ffCount >= MaxDraws())
            {
                ++g_capHit;
                return false;
            }
        }

        // Only additive draws that write no depth go into the layer: their sum, added over the scene later,
        // is the same picture as drawing them over the scene once (they all have ALPHABLENDENABLE, ADD,
        // ONE destination, ONE/SRCALPHA source, ZWRITE off, depth test on). Anything else is forwarded and
        // stays under the night layer.
        const int rBlend = RsSlotOf(D3DRS_ALPHABLENDENABLE), rSrc = RsSlotOf(D3DRS_SRCBLEND);
        const int rDst = RsSlotOf(D3DRS_DESTBLEND), rOp = RsSlotOf(D3DRS_BLENDOP);
        const int rZw = RsSlotOf(D3DRS_ZWRITEENABLE), rZ = RsSlotOf(D3DRS_ZENABLE);
        const bool additive = rBlend >= 0 && g_sh.rs[rBlend] &&
            rOp >= 0 && g_sh.rs[rOp] == D3DBLENDOP_ADD &&
            rDst >= 0 && g_sh.rs[rDst] == D3DBLEND_ONE &&
            rSrc >= 0 && (g_sh.rs[rSrc] == D3DBLEND_ONE || g_sh.rs[rSrc] == D3DBLEND_SRCALPHA) &&
            rZw >= 0 && g_sh.rs[rZw] == 0 &&
            rZ >= 0 && g_sh.rs[rZ] != D3DZB_FALSE;
        if (!additive)
        {
            ++g_skipBlend;
            if (!g_loggedBlendSkip)
            {
                g_loggedBlendSkip = true;
                Log("spellabove: a spell draw is not additive (blend %u op %u src %u dst %u zwrite %u ztest %u): "
                    "forwarded, not layered", rBlend >= 0 ? g_sh.rs[rBlend] : 0u, rOp >= 0 ? g_sh.rs[rOp] : 0u,
                    rSrc >= 0 ? g_sh.rs[rSrc] : 0u, rDst >= 0 ? g_sh.rs[rDst] : 0u,
                    rZw >= 0 ? g_sh.rs[rZw] : 0u, rZ >= 0 ? g_sh.rs[rZ] : 0u);
            }
            return false;
        }
        if (!EnsureStateBlock(dev) || !EnsureLayer(dev))
        {
            ++g_captureFail;
            return false;
        }

        // One line the first time each spell model is kept, for tuning the tables and the match.
        if (geo >= 0 && geo < 1024 && !g_geoKeptLogged[geo])
        {
            g_geoKeptLogged[geo] = true;
            Log("spellabove: first model (geometry) %s: %s nv %u (vb %u), tex %s, prim %d pc %u, vs %p ps %p",
                SpellGeoName(geo), c.up ? (c.upIdx ? "DrawIndexedUP" : "DrawUP") : (c.indexed ? "DrawIndexed" : "Draw"),
                drawVerts, vbVerts, ti >= 0 ? SpellTexName(ti) : "?", static_cast<int>(c.prim), c.primCount, vs, ps);
        }
        if (ti >= 0 && ti < 1024 && !g_texLogged[ti])
        {
            g_texLogged[ti] = true;
            Log("spellabove: first %s %s: %s nv %u (vb %u) prim %d pc %u, fvf 0x%X vs %p ps %p decl %p, blend %u %u/%u "
                "ztest %u func %u zwrite %u atest %u, world (%.1f %.1f %.1f)", model ? "model" : "particle",
                SpellTexName(ti), c.up ? (c.upIdx ? "DrawIndexedUP" : "DrawUP") : (c.indexed ? "DrawIndexed" : "Draw"),
                drawVerts, vbVerts, static_cast<int>(c.prim), c.primCount, g_sh.fvf, vs, ps, g_sh.decl,
                rBlend >= 0 ? g_sh.rs[rBlend] : 0u, rSrc >= 0 ? g_sh.rs[rSrc] : 0u, rDst >= 0 ? g_sh.rs[rDst] : 0u,
                rZ >= 0 ? g_sh.rs[rZ] : 0u, RsSlotOf(D3DRS_ZFUNC) >= 0 ? g_sh.rs[RsSlotOf(D3DRS_ZFUNC)] : 0u,
                rZw >= 0 ? g_sh.rs[rZw] : 0u, RsSlotOf(D3DRS_ALPHATESTENABLE) >= 0
                    ? g_sh.rs[RsSlotOf(D3DRS_ALPHATESTENABLE)] : 0u,
                g_sh.world.m[3][0], g_sh.world.m[3][1], g_sh.world.m[3][2]);
        }
        if (ti >= 0 && ti < 1024)
            ++g_texCount[ti];

        // --- draw it into the spell layer, recording the effects' own depth ----------------------------
        // The device already holds this draw's state, streams and indices (the live vertex buffer: nothing
        // is locked or copied): the render target, the depth-stencil surface and the depth states are
        // switched (straight through the device where the hooks must not see it), the client's own draw
        // call is made once, and everything is put back. The layer has its own plain INTZ depth surface
        // (cleared to 1.0 once a frame), bound in place of the client's depth: the draw tests and writes
        // that depth (LESSEQUAL, ZWRITE on, no bias), so the NEAREST fragment of the effects keeps each
        // pixel's depth and the layer's colour is written as before. The client's own depth surface is
        // never bound here: the depth test against it on the multisampled layer rejected every fragment
        // on ordinary frames (layer4f..layer7). The composite compares the recorded depth against the
        // world's depth texture and hides the pixels behind a wall or a body.
        IDirect3DSurface9* curRT = nullptr;
        if (FAILED(d->GetRenderTarget(dev, 0, &curRT)) || !curRT)
        {
            ++g_captureFail;
            return false;
        }
        IDirect3DSurface9* oldDS = nullptr;
        d->GetDepthStencilSurface(dev, &oldDS);
        // First spell draw of the frame: copy the world's depth (the client's bound depth surface, which the
        // world was just drawn into) into the layer's plain INTZ depth. The layer's draws are then tested
        // against the world in hardware, exactly as the client's own draws are (the client's depth buffer
        // holds the world's geometry, not the effects), so fragments behind a wall or a body never reach
        // the layer. StretchRect on depth must run outside a scene (DXVK): the scene is ended for it.
        if (!g_layerCleared)
        {
            g_layerSnapOk = false;
            if (oldDS && g_layerDepthSurf)
            {
                D3DSURFACE_DESC dd = {};
                oldDS->lpVtbl->GetDesc(oldDS, &dd);
                const bool inScene = SUCCEEDED(d->EndScene(dev));
                const HRESULT hrSnap = d->StretchRect(dev, oldDS, nullptr, g_layerDepthSurf, nullptr, D3DTEXF_NONE);
                if (inScene)
                    d->BeginScene(dev);
                g_layerSnapOk = SUCCEEDED(hrSnap);
                if (!g_loggedSnap || (!g_layerSnapOk && !g_loggedSnapFail))
                {
                    g_loggedSnap = true;
                    if (!g_layerSnapOk)
                        g_loggedSnapFail = true;
                    Log("spellabove: layer depth snapshot: client depth %ux%u fmt %u ms %d -> layer %ux%u INTZ: "
                        "hr=0x%08X (%s)", dd.Width, dd.Height, static_cast<unsigned>(dd.Format),
                        static_cast<int>(dd.MultiSampleType), g_layerW, g_layerH, hrSnap,
                        g_layerSnapOk ? "ok" : "failed, effects drawn without occlusion");
                }
            }
        }
        const HRESULT hrSet = SpellAboveRawSetRT(dev, 0, g_layerSurf);
        const HRESULT hrSetDS = SUCCEEDED(hrSet) ? SpellAboveRawSetDS(dev, g_layerDepthSurf) : hrSet;
        if (FAILED(hrSet) || FAILED(hrSetDS))
        {
            ++g_captureFail;
            if (oldDS) oldDS->lpVtbl->Release(oldDS);
            curRT->lpVtbl->Release(curRT);
            return false;
        }
        if (!g_layerCleared)
        {
            g_layerCleared = true;
            DWORD oldCw = 0, oldScis = 0;
            d->GetRenderState(dev, D3DRS_COLORWRITEENABLE, &oldCw);
            d->GetRenderState(dev, D3DRS_SCISSORTESTENABLE, &oldScis);
            if (oldCw != 0xF) d->SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xF);
            if (oldScis) d->SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
            d->Clear(dev, 0, nullptr, D3DCLEAR_TARGET, 0x00000000u, 1.0f, 0);
            if (!g_layerSnapOk)
                d->Clear(dev, 0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
            if (oldScis) d->SetRenderState(dev, D3DRS_SCISSORTESTENABLE, oldScis);
            if (oldCw != 0xF) d->SetRenderState(dev, D3DRS_COLORWRITEENABLE, oldCw);
        }
        DWORD oldZw = 0, oldSt = 0, oldZ = TRUE, oldFunc = 0, oldBias = 0, oldSlope = 0;
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &oldZw);
        d->GetRenderState(dev, D3DRS_STENCILENABLE, &oldSt);
        d->GetRenderState(dev, D3DRS_ZENABLE, &oldZ);
        d->GetRenderState(dev, D3DRS_ZFUNC, &oldFunc);
        d->GetRenderState(dev, D3DRS_DEPTHBIAS, &oldBias);
        d->GetRenderState(dev, D3DRS_SLOPESCALEDEPTHBIAS, &oldSlope);
        if (!g_dgnCaptureLogged)
        {
            g_dgnCaptureLogged = true;
            D3DSURFACE_DESC rd = {};
            curRT->lpVtbl->GetDesc(curRT, &rd);
            Log("spellabove: capture diag: layer %ux%u fmt %u (plain, own INTZ depth), RT %ux%u fmt %u ms %d, "
                "client ztest %lu func %lu zwrite %lu",
                g_layerW, g_layerH, static_cast<unsigned>(g_layerFmt), rd.Width, rd.Height,
                static_cast<unsigned>(rd.Format), static_cast<int>(rd.MultiSampleType), oldZ, oldFunc, oldZw);
        }
        if (g_layerSnapOk)
        {
            // Test against the world's depth snapshot, write nothing: the snapshot stays the world's depth,
            // and the effects do not hide one another (the client's own spell draws write no depth either).
            d->SetRenderState(dev, D3DRS_ZENABLE, TRUE);
            d->SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
            d->SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
        }
        else
        {
            // No readable world depth: draw the effects as they are, without occlusion.
            d->SetRenderState(dev, D3DRS_ZENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
        }
        d->SetRenderState(dev, D3DRS_DEPTHBIAS, 0);
        d->SetRenderState(dev, D3DRS_SLOPESCALEDEPTHBIAS, 0);
        if (oldSt) d->SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
        HRESULT hrDraw;
        if (c.up)
        {
            if (c.upIdx)
                hrDraw = SpellAboveRawDrawIdxUP(dev, c.prim, c.upMinVertex, c.numVertices, c.primCount, c.upIndices,
                                                c.upIdxFmt, c.upVerts, c.upStride);
            else
                hrDraw = SpellAboveRawDrawUP(dev, c.prim, c.primCount, c.upVerts, c.upStride);
        }
        else if (c.indexed)
            hrDraw = SpellAboveRawDrawIdxPrim(dev, c.prim, c.baseVertex, c.minIndex, c.numVertices, c.startIndex,
                                              c.primCount);
        else
            hrDraw = SpellAboveRawDrawPrim(dev, c.prim, c.startVertex, c.primCount);
        if (oldSt) d->SetRenderState(dev, D3DRS_STENCILENABLE, oldSt);
        d->SetRenderState(dev, D3DRS_SLOPESCALEDEPTHBIAS, oldSlope);
        d->SetRenderState(dev, D3DRS_DEPTHBIAS, oldBias);
        d->SetRenderState(dev, D3DRS_ZFUNC, oldFunc);
        d->SetRenderState(dev, D3DRS_ZENABLE, oldZ);
        d->SetRenderState(dev, D3DRS_ZWRITEENABLE, oldZw);
        SpellAboveRawSetDS(dev, oldDS);
        if (oldDS) oldDS->lpVtbl->Release(oldDS);
        const HRESULT hrBack = SpellAboveRawSetRT(dev, 0, curRT);
        curRT->lpVtbl->Release(curRT);
        if (FAILED(hrDraw) || FAILED(hrBack))
        {
            ++g_captureFail;
            if (!g_loggedLayerErr)
            {
                g_loggedLayerErr = true;
                Log("spellabove: layer draw failed (draw hr=0x%08X, restore hr=0x%08X)", hrDraw, hrBack);
            }
        }

        g_layerUsed = true;
        ++g_matched;
        if (model) ++g_modelN; else ++g_ffN;
        if (vs) ++g_vsN;
        if (c.up) ++g_upN;
        if (model) ++g_modelCount; else ++g_ffCount;
        if (g_cfg.spellabove.log)
            g_capMs += (Now() - t0) * 1000.0;
        // [spellabove] single: the client's own draw is not forwarded (the layer draws it once).
        if (g_cfg.spellabove.single)
        {
            ++g_swallowed;
            ++g_swallowWin;
            return true;
        }
        return false;
    }

    // The render states the hooks mirror, put back through the vtable before the state block restores the
    // rest, so the client's next frame sees its own values.
    const D3DRENDERSTATETYPE kMirrored[] = {
        D3DRS_FOGENABLE, D3DRS_FOGSTART, D3DRS_FOGEND, D3DRS_FOGDENSITY, D3DRS_FOGCOLOR,
    };
    constexpr int kMirroredCount = static_cast<int>(sizeof(kMirrored) / sizeof(kMirrored[0]));
}

// --- shadow of the device state: the setters comfyatmos.cpp's state hooks call (v19) ----------------
// Each is a few memory writes and does nothing while the shadow is invalid (the next capture resyncs it).

int SpellAboveGeoOfVB(IDirect3DVertexBuffer9* vb, unsigned verts, unsigned stride, unsigned long long* outHash)
{
    return GeoOfVB(vb, verts, stride, outHash);
}

unsigned SpellAboveVbLockFails()
{
    return g_vbLockFail;
}

void SpellAboveShadowRS(D3DRENDERSTATETYPE st, DWORD value)
{
    if (!g_sh.valid)
        return;
    const int i = RsSlotOf(st);
    if (i >= 0)
        g_sh.rs[i] = value;
}

void SpellAboveShadowTSS(DWORD stage, D3DTEXTURESTAGESTATETYPE st, DWORD value)
{
    if (!g_sh.valid || stage >= kStages)
        return;
    InitSlots();
    const int v = static_cast<int>(st);
    if (v >= 0 && v < 33 && g_tssSlot[v] >= 0)
        g_sh.tss[stage][g_tssSlot[v]] = value;
}

void SpellAboveShadowSamp(DWORD stage, D3DSAMPLERSTATETYPE st, DWORD value)
{
    if (!g_sh.valid || stage >= kStages)
        return;
    InitSlots();
    const int v = static_cast<int>(st);
    if (v >= 0 && v < 12 && g_sampSlot[v] >= 0)
        g_sh.samp[stage][g_sampSlot[v]] = value;
}

void SpellAboveShadowTexture(DWORD stage, IDirect3DBaseTexture9* tex)
{
    if (!g_sh.valid || stage >= kStages)
        return;
    ShadowAssign(g_sh.tex[stage], tex);
}

void SpellAboveShadowVS(IDirect3DVertexShader9* vs)
{
    if (g_sh.valid)
        ShadowAssign(g_sh.vs, vs);
}

void SpellAboveShadowPS(IDirect3DPixelShader9* ps)
{
    if (g_sh.valid)
        ShadowAssign(g_sh.ps, ps);
}

void SpellAboveShadowVSConst(UINT reg, const float* data, UINT count)
{
    if (!g_sh.valid || !data || reg >= kVsConsts)
        return;
    if (count > kVsConsts - reg)
        count = kVsConsts - reg;
    std::memcpy(g_sh.vsConsts + static_cast<size_t>(reg) * 4, data, static_cast<size_t>(count) * 16);
}

void SpellAboveShadowPSConst(UINT reg, const float* data, UINT count)
{
    if (!g_sh.valid || !data || reg >= kMaxPsConsts)
        return;
    if (count > kMaxPsConsts - reg)
        count = kMaxPsConsts - reg;
    std::memcpy(g_sh.psConsts + static_cast<size_t>(reg) * 4, data, static_cast<size_t>(count) * 16);
}

void SpellAboveShadowFVF(DWORD fvf)
{
    if (!g_sh.valid)
        return;
    g_sh.fvf = fvf;
    ShadowRelease(g_sh.decl);
}

void SpellAboveShadowDecl(IDirect3DVertexDeclaration9* decl)
{
    if (!g_sh.valid)
        return;
    ShadowAssign(g_sh.decl, decl);
    g_sh.fvf = 0;
}

void SpellAboveShadowTransform(D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m)
{
    if (!g_sh.valid || !m)
        return;
    const int v = static_cast<int>(st);
    if (st == D3DTS_WORLD)
        g_sh.world = *m;
    else if (st == D3DTS_VIEW)
        g_sh.view = *m;
    else if (st == D3DTS_PROJECTION)
        g_sh.proj = *m;
    else if (v >= static_cast<int>(D3DTS_TEXTURE0) && v < static_cast<int>(D3DTS_TEXTURE0) + kStages)
        g_sh.texXf[v - static_cast<int>(D3DTS_TEXTURE0)] = *m;
}

void SpellAboveShadowLight(DWORD index, const D3DLIGHT9* light)
{
    if (!g_sh.valid || index >= 8 || !light)
        return;
    g_sh.lights[index] = *light;
}

void SpellAboveShadowLightEnable(DWORD index, BOOL on)
{
    if (!g_sh.valid || index >= 8)
        return;
    g_sh.lightOn[index] = on;
}

void SpellAboveShadowStream(UINT slot, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride)
{
    if (!g_sh.valid || slot != 0)
        return;
    ShadowAssign(g_sh.vb, vb);
    g_sh.vbOff = offset;
    g_sh.vbStride = stride;
}

void SpellAboveShadowIndices(IDirect3DIndexBuffer9* ib)
{
    if (g_sh.valid)
        ShadowAssign(g_sh.ib, ib);
}

void SpellAboveShadowViewport(const D3DVIEWPORT9* vp)
{
    if (g_sh.valid && vp)
        g_sh.vp = *vp;
}

void SpellAboveShadowInvalidate(int why)
{
    if (!g_sh.valid)
        return;
    g_sh.valid = false;
    switch (why)
    {
    case 1: ++g_invApply; break;
    case 2: ++g_invMul; break;
    case 3: ++g_invReset; break;
    default: ++g_invOther; break;
    }
}

// MultiplyTransform changes the transforms only: re-read those instead of dropping the whole shadow (v20).
void SpellAboveShadowResyncTransforms(IDirect3DDevice9* dev)
{
    if (!g_sh.valid || !dev)
        return;
    auto* d = dev->lpVtbl;
    d->GetTransform(dev, D3DTS_WORLD, &g_sh.world);
    d->GetTransform(dev, D3DTS_VIEW, &g_sh.view);
    d->GetTransform(dev, D3DTS_PROJECTION, &g_sh.proj);
    for (int s = 0; s < kStages; ++s)
        d->GetTransform(dev, static_cast<D3DTRANSFORMSTATETYPE>(D3DTS_TEXTURE0 + s), &g_sh.texXf[s]);
}

void SpellAboveFrameBegin()
{
    // If the last frame passed without a compose (no world end seen: no night layer either), do not
    // intercept this frame on the strength of an older frame's darkness; wait until a compose confirms it.
    if (!g_replaySeen)
        g_nightDarkenedLast = false;
    g_replaySeen = false;
    g_layerUsed = false;
    g_layerCleared = false;
    g_layerSnapOk = false;
    g_ffCount = 0;
    g_modelCount = 0;
    g_swallowed = 0;
    ++g_frameNo;
    ++g_frames;
    SpellTexFrame();
}

void SpellAboveReset()
{
    SpellLightReset();
    g_layerUsed = false;
    g_layerCleared = false;
    SafeRelease(g_layerSurf);
    SafeRelease(g_layerDepthSurf);
    SafeRelease(g_layerDepthTex);
    SafeRelease(g_resolveSurf);
    SafeRelease(g_resolveTex);
    SafeRelease(g_compPs);
    SafeRelease(g_probePs);
    SafeRelease(g_dgnA); SafeRelease(g_dgnB); SafeRelease(g_dgnSA); SafeRelease(g_dgnSB);
    g_dgnW = g_dgnH = 0; g_dgnN = 0; g_dgnLast = 0.0;
    g_compTried = false;
    g_compOk = false;
    g_probeTried = false;
    g_probeOk = false;
    g_layerSnapOk = false;
    g_loggedSnap = false;
    g_loggedSnapFail = false;
    g_layerW = g_layerH = 0;
    g_layerFmt = D3DFMT_UNKNOWN;
    g_layerMs = D3DMULTISAMPLE_NONE;
    g_layerQ = 0;
    g_layerCleared = false;
    g_ffCount = 0;
    g_modelCount = 0;
    g_swallowed = 0;
    g_swallowWin = 0;
    g_shResyncs = 0;
    g_nightDarkenedLast = false;
    g_replaySeen = false;
    g_replayBroken = false;
    g_invApply = g_invMul = g_invReset = g_invOther = 0;
    ShadowReset();
    g_loggedComp = false;
    g_loggedLayerErr = false;
    g_captureFail = 0;
    g_composites = 0;
    g_loggedBlendSkip = false;
    SafeRelease(g_sb);
    g_failed = false;
    g_loggedSbFail = false;
    g_lastLog = 0.0;
    std::memset(g_texLogged, 0, sizeof(g_texLogged));
    std::memset(g_missLogged, 0, sizeof(g_missLogged));
    std::memset(g_missWin, 0, sizeof(g_missWin));
    std::memset(g_missWinNv, 0, sizeof(g_missWinNv));
    std::memset(g_missWinVb, 0, sizeof(g_missWinVb));
    std::memset(g_geoLogged, 0, sizeof(g_geoLogged));
    std::memset(g_geoKeptLogged, 0, sizeof(g_geoKeptLogged));
    g_vbGeo.clear();
    std::memset(g_texCount, 0, sizeof(g_texCount));
    g_unkSeen.clear();
}

bool SpellAboveNoteDrawVB(IDirect3DDevice9* dev, bool indexed, D3DPRIMITIVETYPE prim, INT baseVertex, UINT minIndex,
                          UINT numVertices, UINT startIndex, UINT primCount, UINT startVertex, UINT vertexCount)
{
    if (!g_cfg.master || !g_cfg.spellabove.enabled || g_failed)
        return false;
    DrawCall c;
    c.indexed = indexed;
    c.prim = prim;
    c.baseVertex = baseVertex;
    c.minIndex = minIndex;
    c.numVertices = numVertices;
    c.startIndex = startIndex;
    c.primCount = primCount;
    c.startVertex = startVertex;
    c.vertexCount = vertexCount;
    return CaptureDraw(dev, c);
}

bool SpellAboveNoteDrawUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT primCount, const void* verts, UINT stride)
{
    if (!g_cfg.master || !g_cfg.spellabove.enabled || g_failed)
        return false;
    DrawCall c;
    c.up = true;
    c.prim = prim;
    c.primCount = primCount;
    c.vertexCount = VertsOf(prim, primCount);
    c.upVerts = verts;
    c.upStride = stride;
    return CaptureDraw(dev, c);
}

bool SpellAboveNoteDrawIdxUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT minVertex, UINT numVertices,
                             UINT primCount, const void* indices, D3DFORMAT indexFmt, const void* verts, UINT stride)
{
    if (!g_cfg.master || !g_cfg.spellabove.enabled || g_failed)
        return false;
    DrawCall c;
    c.up = true;
    c.upIdx = true;
    c.indexed = true;
    c.prim = prim;
    c.upMinVertex = minVertex;
    c.numVertices = numVertices;
    c.primCount = primCount;
    c.upIndices = indices;
    c.upIdxFmt = indexFmt;
    c.upVerts = verts;
    c.upStride = stride;
    return CaptureDraw(dev, c);
}

void SpellAboveReplay(IDirect3DDevice9* dev, bool nightDarkened)
{
    g_replaySeen = true;
    ++g_replayCalls;
    if (nightDarkened) ++g_replayDark;
    g_nightDarkenedLast = nightDarkened;   // next frame's intercept decision
    if (!g_layerUsed)
        return;
    // The layer is composed whenever it has anything, at night, by day, in shade or in the one dusk/dawn
    // frame where Night Darkness did not run: swallowed draws would otherwise vanish.
    if (!g_cfg.master || !g_cfg.spellabove.enabled || g_failed)
        return;
    if (!EnsureStateBlock(dev) || !g_layerSurf || !g_resolveSurf || !g_resolveTex)
        return;
    const double t0 = g_cfg.spellabove.log ? Now() : 0.0;
    auto* d = dev->lpVtbl;

    // --- resolve the layer to its texture (outside the scene, as depth.cpp resolves the world depth) ---
    const bool inScene = SUCCEEDED(d->EndScene(dev));
    const HRESULT hrRes = SpellAboveRawStretchRect(dev, g_layerSurf, nullptr, g_resolveSurf, nullptr, D3DTEXF_NONE);
    if (inScene)
        d->BeginScene(dev);
    if (FAILED(hrRes))
    {
        ++g_captureFail;
        if (!g_loggedLayerErr)
        {
            g_loggedLayerErr = true;
            Log("spellabove: resolving the spell layer failed (hr=0x%08X)", hrRes);
        }
        return;
    }
    DiagLayerOnce(dev);

    // --- save the device state -----------------------------------------------------------------------
    IDirect3DSurface9* oldRT = nullptr;
    d->GetRenderTarget(dev, 0, &oldRT);
    D3DSURFACE_DESC rtD = {};
    if (oldRT) oldRT->lpVtbl->GetDesc(oldRT, &rtD);
    g_sb->lpVtbl->Capture(g_sb);
    DWORD savedMirror[kMirroredCount] = {};
    for (int i = 0; i < kMirroredCount; ++i)
        d->GetRenderState(dev, kMirrored[i], &savedMirror[i]);
    IDirect3DBaseTexture9* oldTex[kStages] = {};
    for (int s = 0; s < kStages; ++s)
        d->GetTexture(dev, s, &oldTex[s]);
    IDirect3DVertexShader9* oldVS = nullptr;
    IDirect3DPixelShader9* oldPS = nullptr;
    d->GetVertexShader(dev, &oldVS);
    d->GetPixelShader(dev, &oldPS);
    DWORD oldFVF = 0;
    d->GetFVF(dev, &oldFVF);
    IDirect3DVertexDeclaration9* oldDecl = nullptr;
    d->GetVertexDeclaration(dev, &oldDecl);
    D3DVIEWPORT9 oldVp = {};
    d->GetViewport(dev, &oldVp);
    static float savedVS[kVsConsts * 4];
    static float savedPS[kMaxPsConsts * 4];
    UINT psSave = PsConstCount(dev);
    if (FAILED(d->GetPixelShaderConstantF(dev, 0, savedPS, psSave)))
    {
        psSave = 32;
        if (FAILED(d->GetPixelShaderConstantF(dev, 0, savedPS, psSave)))
            psSave = 0;
    }
    d->GetVertexShaderConstantF(dev, 0, savedVS, kVsConsts);

    // --- diagnostic: the target before the quad -------------------------------------------------------
    const bool dgn = DgnDue() && rtD.Width && rtD.Height && DgnTargets(dev, rtD.Width, rtD.Height) &&
                     oldRT && SUCCEEDED(SpellAboveRawStretchRect(dev, oldRT, nullptr, g_dgnA, nullptr, D3DTEXF_NONE));
    // --- add the layer over the whole screen ---------------------------------------------------------
    D3DVIEWPORT9 full = { 0, 0, rtD.Width ? rtD.Width : g_layerW, rtD.Height ? rtD.Height : g_layerH, 0.0f, 1.0f };
    if (!full.Width || !full.Height)
        full = oldVp;
    d->SetViewport(dev, &full);
    d->SetRenderState(dev, D3DRS_ZENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(dev, D3DRS_SRCBLEND, D3DBLEND_ONE);
    d->SetRenderState(dev, D3DRS_DESTBLEND, D3DBLEND_ONE);
    d->SetRenderState(dev, D3DRS_BLENDOP, D3DBLENDOP_ADD);
    d->SetRenderState(dev, D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_CLIPPLANEENABLE, 0);
    d->SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(dev, D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_LIGHTING, FALSE);
    d->SetRenderState(dev, D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    d->SetRenderState(dev, D3DRS_DITHERENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_MULTISAMPLEMASK, 0xFFFFFFFF);
    d->SetRenderState(dev, D3DRS_TEXTUREFACTOR, 0xFFFFFFFF);
    d->SetRenderState(dev, D3DRS_INDEXEDVERTEXBLENDENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_POINTSPRITEENABLE, FALSE);
    d->SetRenderState(dev, D3DRS_POINTSCALEENABLE, FALSE);
    for (int i = 0; i < 4; ++i)
        d->SetRenderState(dev, static_cast<D3DRENDERSTATETYPE>(D3DRS_WRAP0 + i), 0);
    // The world's depth as depth.cpp resolved it at the world's end: the composite hides the effects behind
    // it. Without it (depth off, or the resolve failed) the effects' own depth goes into both depth slots,
    // so the compare keeps every pixel and the effects stay bright.
    IDirect3DTexture9* worldDepth = DepthWorldTexture();
    const float depthEps = worldDepth ? 0.0002f : 1.0f;
    IDirect3DBaseTexture9* depthForShader = worldDepth ? reinterpret_cast<IDirect3DBaseTexture9*>(worldDepth)
                                                       : reinterpret_cast<IDirect3DBaseTexture9*>(g_layerDepthTex);
    d->SetVertexShader(dev, nullptr);
    d->SetPixelShader(dev, nullptr);
    for (int s = 0; s < kStages; ++s)
        d->SetTexture(dev, s, s == 0 ? reinterpret_cast<IDirect3DBaseTexture9*>(g_resolveTex)
                                   : (s == 1 || s == 2) ? depthForShader : nullptr);
    d->SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(dev, 0, D3DTSS_COLORARG2, D3DTA_CURRENT);
    d->SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(dev, 0, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
    d->SetTextureStageState(dev, 0, D3DTSS_TEXCOORDINDEX, 0);
    d->SetTextureStageState(dev, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(dev, 0, D3DTSS_RESULTARG, D3DTA_CURRENT);
    for (int s = 1; s < kStages; ++s)
    {
        d->SetTextureStageState(dev, s, D3DTSS_COLOROP, D3DTOP_DISABLE);
        d->SetTextureStageState(dev, s, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        d->SetTextureStageState(dev, s, D3DTSS_RESULTARG, D3DTA_CURRENT);
    }
    d->SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(dev, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(dev, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetSamplerState(dev, 0, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
    d->SetSamplerState(dev, 0, D3DSAMP_SRGBTEXTURE, FALSE);
    for (int s = 1; s <= 2; ++s)
    {
        d->SetSamplerState(dev, s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        d->SetSamplerState(dev, s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        d->SetSamplerState(dev, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        d->SetSamplerState(dev, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        d->SetSamplerState(dev, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        d->SetSamplerState(dev, s, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
        d->SetSamplerState(dev, s, D3DSAMP_SRGBTEXTURE, FALSE);
    }
    const bool haveComp = EnsureCompositeShaders(dev);
    HRESULT hrQuad = E_FAIL;
    if (haveComp)
    {
        d->SetVertexShader(dev, nullptr);
        d->SetPixelShader(dev, g_compPs);
        const float keep[4] = { g_cfg.night.keepSpells * 0.01f, depthEps, 0.0f, 0.0f };
        d->SetPixelShaderConstantF(dev, 0, keep, 1);
        // Pre-transformed vertices with D3D9's half-pixel offset, the quad grade.cpp draws (proven under DXVK).
        const float fw = static_cast<float>(full.Width) - 0.5f, fh = static_cast<float>(full.Height) - 0.5f;
        const QuadVertex q[4] = {
            { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
            {  fw,   -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
            { -0.5f,  fh,   0.0f, 1.0f, 0.0f, 1.0f },
            {  fw,    fh,   0.0f, 1.0f, 1.0f, 1.0f },
        };
        d->SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
        hrQuad = SpellAboveRawDrawUP(dev, D3DPT_TRIANGLESTRIP, 2, q, sizeof(QuadVertex));
    }
    ++g_composites;
    if (dgn)
    {
        g_dgnLast = Now();
        ++g_dgnN;
        g_diagLayerDone = false;   // measure the resolved layer's pixels for this diagnostic
        DiagLayerOnce(dev);
        unsigned changed = 0;
        unsigned long long added = 0;
        bool readOk = false;
        if (SUCCEEDED(SpellAboveRawStretchRect(dev, oldRT, nullptr, g_dgnB, nullptr, D3DTEXF_NONE)) &&
            SUCCEEDED(d->GetRenderTargetData(dev, g_dgnA, g_dgnSA)) &&
            SUCCEEDED(d->GetRenderTargetData(dev, g_dgnB, g_dgnSB)))
        {
            D3DLOCKED_RECT la = {}, lb = {};
            if (SUCCEEDED(g_dgnSA->lpVtbl->LockRect(g_dgnSA, &la, nullptr, D3DLOCK_READONLY)) &&
                SUCCEEDED(g_dgnSB->lpVtbl->LockRect(g_dgnSB, &lb, nullptr, D3DLOCK_READONLY)))
            {
                readOk = true;
                for (UINT y = 0; y < g_dgnH; ++y)
                {
                    const DWORD* ra = reinterpret_cast<const DWORD*>(static_cast<const char*>(la.pBits) + y * la.Pitch);
                    const DWORD* rb = reinterpret_cast<const DWORD*>(static_cast<const char*>(lb.pBits) + y * lb.Pitch);
                    for (UINT x = 0; x < g_dgnW; ++x)
                    {
                        if (ra[x] != rb[x])
                        {
                            ++changed;
                            const int dr = static_cast<int>((rb[x] >> 16) & 0xFF) - static_cast<int>((ra[x] >> 16) & 0xFF);
                            added += static_cast<unsigned long long>(dr > 0 ? dr : 0);
                        }
                    }
                }
                g_dgnSA->lpVtbl->UnlockRect(g_dgnSA);
                g_dgnSB->lpVtbl->UnlockRect(g_dgnSB);
            }
        }
        IDirect3DSurface9* curDS = nullptr;
        d->GetDepthStencilSurface(dev, &curDS);
        D3DSURFACE_DESC dds = {};
        if (curDS) { curDS->lpVtbl->GetDesc(curDS, &dds); curDS->lpVtbl->Release(curDS); }
        IDirect3DSurface9* bb = nullptr;
        d->GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
        Log("spellabove: composite diag #%u: quad hr=0x%08X, RT==BB %d, rt %ux%u ms %d, DS %ux%u fmt %u ms %d, "
            "vp %lu,%lu %lux%lu, readback %s, changed px %u, added red %llu, layer nonzero px %u, "
            "seen %u matched %u swallowed %u ff %u models %u cleared %d",
            g_dgnN, hrQuad, bb && bb == oldRT ? 1 : 0, rtD.Width, rtD.Height,
            static_cast<int>(rtD.MultiSampleType), dds.Width, dds.Height, static_cast<unsigned>(dds.Format),
            static_cast<int>(dds.MultiSampleType), full.X, full.Y, full.Width, full.Height,
            readOk ? "ok" : "failed", changed, added, g_diagLayerPx,
            g_seen, g_matched, g_swallowed, g_ffCount, g_modelCount, g_layerCleared ? 1 : 0);
        if (bb) bb->lpVtbl->Release(bb);

        // --- diagnostic: what the depth textures hold (read back through a probe quad into g_dgnA) ---------
        unsigned wdZero = 0, wdFull = 0, ldZero = 0, ldFull = 0, ldMid = 0, visOff = 0;
        double sumWd = 0.0, sumLd = 0.0;
        bool probeOk = false;
        D3DSURFACE_DESC wdesc = {};
        if (worldDepth) worldDepth->lpVtbl->GetLevelDesc(worldDepth, 0, &wdesc);
        if (g_dgnW && g_dgnH && EnsureProbeShader(dev))
        {
            IDirect3DSurface9* dsBefore = nullptr;
            d->GetDepthStencilSurface(dev, &dsBefore);
            d->SetRenderTarget(dev, 0, g_dgnA);
            d->SetDepthStencilSurface(dev, nullptr);
            d->SetRenderState(dev, D3DRS_ZENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_ALPHABLENDENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_FOGENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_STENCILENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_SCISSORTESTENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_COLORWRITEENABLE, 0xF);
            d->SetRenderState(dev, D3DRS_SRGBWRITEENABLE, FALSE);
            d->SetRenderState(dev, D3DRS_CLIPPLANEENABLE, 0);
            d->SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
            D3DVIEWPORT9 pv = { 0, 0, g_dgnW, g_dgnH, 0.0f, 1.0f };
            d->SetViewport(dev, &pv);
            d->SetVertexShader(dev, nullptr);
            d->SetPixelShader(dev, g_probePs);
            const float pk[4] = { 0.0f, depthEps, 0.0f, 0.0f };
            d->SetPixelShaderConstantF(dev, 0, pk, 1);
            const float pw = static_cast<float>(g_dgnW) - 0.5f, ph = static_cast<float>(g_dgnH) - 0.5f;
            const QuadVertex qp[4] = {
                { -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, 0.0f },
                {  pw,   -0.5f, 0.0f, 1.0f, 1.0f, 0.0f },
                { -0.5f,  ph,   0.0f, 1.0f, 0.0f, 1.0f },
                {  pw,   ph,   0.0f, 1.0f, 1.0f, 1.0f },
            };
            d->SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_TEX1);
            const HRESULT hrP = SpellAboveRawDrawUP(dev, D3DPT_TRIANGLESTRIP, 2, qp, sizeof(QuadVertex));
            if (SUCCEEDED(hrP) && SUCCEEDED(d->GetRenderTargetData(dev, g_dgnA, g_dgnSA)))
            {
                D3DLOCKED_RECT lp = {};
                if (SUCCEEDED(g_dgnSA->lpVtbl->LockRect(g_dgnSA, &lp, nullptr, D3DLOCK_READONLY)))
                {
                    probeOk = true;
                    for (UINT y = 0; y < g_dgnH; ++y)
                    {
                        const DWORD* row = reinterpret_cast<const DWORD*>(static_cast<const char*>(lp.pBits) + y * lp.Pitch);
                        for (UINT x = 0; x < g_dgnW; ++x)
                        {
                            const DWORD px = row[x];
                            const unsigned wr = (px >> 16) & 0xFF, lr = (px >> 8) & 0xFF, br = px & 0xFF;
                            if (wr == 0) ++wdZero; else if (wr == 255) ++wdFull;
                            if (lr == 0) ++ldZero; else if (lr == 255) ++ldFull; else ++ldMid;
                            if (br < 128) ++visOff;
                            sumWd += wr / 255.0;
                            sumLd += lr / 255.0;
                        }
                    }
                    g_dgnSA->lpVtbl->UnlockRect(g_dgnSA);
                }
            }
            d->SetRenderTarget(dev, 0, oldRT);
            d->SetDepthStencilSurface(dev, dsBefore);
            if (dsBefore) dsBefore->lpVtbl->Release(dsBefore);
        }
        const double np = static_cast<double>(g_dgnW) * static_cast<double>(g_dgnH);
        Log("spellabove: depth probe #%u: worldDepth %p (%ux%u fmt %u ms %d) layerDepth %p snap %d eps %.4f, probe %s: "
            "px %.0f, wd zero %u full %u avg %.4f; ld zero %u full %u mid %u avg %.4f; compare hides %u",
            g_dgnN, worldDepth, wdesc.Width, wdesc.Height, static_cast<unsigned>(wdesc.Format),
            static_cast<int>(wdesc.MultiSampleType), g_layerDepthTex, g_layerSnapOk ? 1 : 0, depthEps,
            probeOk ? "ok" : "failed", np, wdZero, wdFull, np > 0.0 ? sumWd / np : 0.0, ldZero, ldFull, ldMid,
            np > 0.0 ? sumLd / np : 0.0, visOff);
    }
    if (!g_loggedComp)
    {
        g_loggedComp = true;
        Log("spellabove: first composite: quad hr=0x%08X, ps %p, layer %ux%u ms %d, layer nonzero px %u, keepSpells %.0f (c0 %.2f)",
            hrQuad, g_compPs, g_layerW, g_layerH, static_cast<int>(g_layerMs), g_diagLayerPx,
            g_cfg.night.keepSpells, g_cfg.night.keepSpells * 0.01f);
    }

    // --- restore -------------------------------------------------------------------------------------
    for (int i = 0; i < kMirroredCount; ++i)
        d->SetRenderState(dev, kMirrored[i], savedMirror[i]);
    for (int s = 0; s < kStages; ++s)
        d->SetTexture(dev, s, oldTex[s]);
    d->SetVertexShader(dev, oldVS);
    d->SetPixelShader(dev, oldPS);
    d->SetFVF(dev, oldFVF);
    if (oldDecl)
        d->SetVertexDeclaration(dev, oldDecl);
    d->SetViewport(dev, &oldVp);
    g_sb->lpVtbl->Apply(g_sb);
    SpellAboveShadowInvalidate(1);   // the state block restored the device behind the hooks: resync next capture
    d->SetVertexShaderConstantF(dev, 0, savedVS, kVsConsts);
    if (psSave)
        d->SetPixelShaderConstantF(dev, 0, savedPS, psSave);

    SafeRelease(oldRT);
    for (int s = 0; s < kStages; ++s)
        SafeRelease(oldTex[s]);
    SafeRelease(oldVS);
    SafeRelease(oldPS);
    SafeRelease(oldDecl);
    if (g_cfg.spellabove.log)
        g_compositeMs += (Now() - t0) * 1000.0;
}
