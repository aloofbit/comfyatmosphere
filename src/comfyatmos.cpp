// comfyatmos: the atmosphere effects for the 1.12 client.
//
// Same shape as comfygrass: loaded by VanillaFixes from dlls.txt, attaches by patching DXVK's shared
// IDirect3DDevice9 vtable in place (found through a throwaway device of our own), and is tuned from an
// ini that reloads in game. See comfygrass/src/README.md for why each of those choices was made.
//
// The game's own fog goes through unchanged (2026-09-30: the old fog, which rewrote it, was removed). Its
// start, end and colour are mirrored, for the passes that fade with it (WorldFog, WorldFogColor).
//
// The grass in the wind is drawn here since 2026-10-06 (grass.cpp); it was comfygrass.dll before. Where an old
// comfygrass.dll is still listed in dlls.txt, its grass is drawn and ours stays off, and comfyatmos still waits for
// it to patch first, as it did for the old fog: whichever DLL patches last sits outermost.
//
// The time of day is set here since 2026-10-07 (timeofday.cpp); it was comfytime.dll before. Where an old
// comfytime.dll is still loaded, its time is shown and ours stays off.

#define CINTERFACE // C-style IDirect3DDevice9Vtbl, so slots are patched by name, not by index
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <d3d9.h>

#include "beacon.h"
#include "bench.h"
#include <intrin.h>
#include "bodymask.h"
#include "client.h"
#include "common.h"
#include "cover.h"
#include "config.h"
#include "cvars.h"
#include "report.h"
#include "depth.h"
#include "grade.h"
#include "clouds.h"
#include "weather.h"
#include "grass.h"
#include "lights.h"
#include "lampglow.h"
#include "spellabove.h"
#include "spelllight.h"
#include "spells.h"
#include "lamps.h"
#include "rays.h"
#include "shadercache.h"
#include "shadow.h"
#include "sun.h"
#include "sundot.h"
#include "sunshadows.h"
#include "gameglow.h"
#include "terrainshade.h"
#include "timeofday.h"
#include "mapterrain.h"
#include "mapm2.h"
#include "memtrace.h"
#include "volume.h"
#include "water.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
    wchar_t g_iniPath[MAX_PATH] = {};
    wchar_t g_logPath[MAX_PATH] = {};

    // The attach thread and the render thread both log; one lock keeps lines whole.
    CRITICAL_SECTION g_lock;
    bool             g_lockReady = false;

    struct Guard
    {
        Guard()  { if (g_lockReady) EnterCriticalSection(&g_lock); }
        ~Guard() { if (g_lockReady) LeaveCriticalSection(&g_lock); }
    };
}

void Log(const char* fmt, ...)
{
    if (!g_cfg.logEnabled)
        return;
    Guard g;
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath, L"a") != 0 || !f)
        return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

double Now()
{
    static double inv = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * inv;
}

// The start-up measurement (2026-10-06, the owner: can the effects come in one by one at sign-in, not all at once?).
// Every pass compiles its shaders through D3DCompile from here, so a wrapper times each one, and the first 90 s in
// the world log each frame over 40 ms with the compiles inside it. The passes' own lines ("shaders compiled",
// "targets built", "mask ready") fall between them, so a slow frame can be matched to what was built in it.
namespace
{
    PFN_D3DCompile g_realCompile = nullptr;
    double         g_compileMsFrame = 0.0, g_compileMsAll = 0.0;
    unsigned       g_compilesFrame = 0, g_compilesAll = 0;
    std::string    g_compileNames;   // this frame's, for its line
    double         g_firstWorld = 0.0;   // the first frame with the world (Now())
    double         g_effectsAt = 0.0;    // the first compile the game's thread asked for after it: the effects start

    HRESULT WINAPI TimedCompile(LPCVOID src, SIZE_T size, LPCSTR name, const void* defines, void* include, LPCSTR entry,
                                LPCSTR target, UINT f1, UINT f2, OgBlob** code, OgBlob** errs)
    {
        const double t0 = Now();
        // Not the grass's shader (2026-10-06): the grass draws from the world's first frames, while the game is still
        // loading it, and with it the effects started at 1.3 s instead of about 21 s, so the load's own slow frames
        // counted against the effects. The grass costs nothing at the start (comfygrass ran there before the merge).
        if (g_firstWorld > 0.0 && g_effectsAt == 0.0 && !(name && strcmp(name, "grass") == 0))
            g_effectsAt = t0;
        const HRESULT hr = ShaderCacheCompile(g_realCompile, src, size, name, defines, include, entry, target, f1, f2,
                                              code, errs);   // the cache and its worker (shadercache.cpp)
        const double ms = (Now() - t0) * 1000.0;
        g_compileMsFrame += ms;
        g_compileMsAll += ms;
        ++g_compilesFrame;
        ++g_compilesAll;
        char one[160];
        _snprintf_s(one, sizeof(one), _TRUNCATE, "%s%s %s %.0f ms", g_compileNames.empty() ? "" : ", ",
                    name ? name : "(unnamed)", target ? target : "", ms);
        if (g_compileNames.size() < 900)
            g_compileNames += one;
        Log("startup: %s (%s, %u bytes of HLSL) ready in %.1f ms", name ? name : "(unnamed)", target ? target : "?",
            static_cast<unsigned>(size), ms);
        return hr;
    }
}

FARPROC CompilerProc(const char* name)
{
    static HMODULE comp = [] {
        HMODULE m = GetModuleHandleA("d3dcompiler_47.dll");
        return m ? m : LoadLibraryA("d3dcompiler_47.dll");
    }();
    FARPROC p = comp ? GetProcAddress(comp, name) : nullptr;
    if (p && strcmp(name, "D3DCompile") == 0)
    {
        g_realCompile = reinterpret_cast<PFN_D3DCompile>(p);
        return reinterpret_cast<FARPROC>(&TimedCompile);
    }
    return p;
}

// At each Present: the frame's time, and for the first 90 s with the world drawn every frame over 40 ms.
static void StartupFrame(bool world)
{
    static double last = 0.0, lastSlow = 0.0, worst = 0.0, worstAfter = 0.0;
    static unsigned frames = 0, slow = 0, slowAfter = 0;
    double& firstWorld = g_firstWorld;
    static bool done = false;
    const double now = Now();
    const double ms = last > 0.0 ? (now - last) * 1000.0 : 0.0;
    last = now;
    if (!done && world && firstWorld == 0.0)
    {
        firstWorld = now;
        Log("startup: the first frame with the world; %u shaders compiled before it, in %.0f ms", g_compilesAll,
            g_compileMsAll);
    }
    if (!done && firstWorld > 0.0)
    {
        ++frames;
        if (ms > 40.0)
        {
            ++slow;
            lastSlow = now;
            worst = (std::max)(worst, ms);
            if (g_effectsAt > 0.0)
            {
                ++slowAfter;
                worstAfter = (std::max)(worstAfter, ms);
            }
            Log("startup: world frame %u at %.2f s took %.0f ms; %u compiles in it, %.0f ms%s%s%s", frames,
                now - firstWorld, ms, g_compilesFrame, g_compileMsFrame, g_compileNames.empty() ? "" : " (",
                g_compileNames.c_str(), g_compileNames.empty() ? "" : ")");
        }
        if (now - firstWorld > 90.0)
        {
            done = true;
            // The effects' own start (2026-10-06, for tests\load-performance): the frames before it are the game
            // loading the world, with nothing of ours in them.
            Log("startup: 90 s in the world: %u frames, %u over 40 ms (the worst %.0f ms), the last at %.1f s; %u shaders "
                "compiled in all, %.0f ms; the effects started at %.1f s, the worst frame from then %.0f ms, %u over 40 ms",
                frames, slow, worst, lastSlow > 0.0 ? lastSlow - firstWorld : 0.0, g_compilesAll, g_compileMsAll,
                g_effectsAt > 0.0 ? g_effectsAt - firstWorld : 0.0, worstAfter, slowAfter);
        }
    }
    g_compileMsFrame = 0.0;
    g_compilesFrame = 0;
    g_compileNames.clear();
}

namespace
{
    void ForgetMistTextures();   // below, with the rain mist
    bool MistFileReady();
    void SplashFileReady();
}

namespace
{
    inline float D2F(DWORD d) { float f; memcpy(&f, &d, 4); return f; }
    inline DWORD F2D(float f) { DWORD d; memcpy(&d, &f, 4); return d; }
    inline float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

    // Each slot patched, for the hot reload's detach (ComfyHotDetach): the slot, our hook, and where its original is.
    struct Patched
    {
        void** slot;
        void*  hook;
        void** orig;
    };
    std::vector<Patched> g_patched;

    // comfyhot.dll's calls, when it loaded this copy (the hot reload, see HotDetach).
    using HotHookFn   = BOOL (*)(void** slot, void* hook, void** origOut);
    using HotUnhookFn = BOOL (*)(void* hook);
    using HotPutFn    = void (*)(const char* key, const char* value);
    using HotGetFn    = DWORD (*)(const char* key, char* out, DWORD cap);

    template <class Fn> Fn HotCall(const char* name)
    {
        HMODULE hot = GetModuleHandleA("comfyhot.dll");
        return hot ? reinterpret_cast<Fn>(GetProcAddress(hot, name)) : nullptr;
    }

    // Same as comfygrass's, except the write is a compare-exchange: two mods patch these slots, and a
    // plain read-then-write racing another installer can silently drop one of the two hooks.
    bool HookSlot(void** slot, void* hook, void** origOut)
    {
        if (*slot == hook)
            return true;
        g_patched.push_back({ slot, hook, origOut });
        if (const auto hot = HotCall<HotHookFn>("ComfyHotHookSlot"))
            return hot(slot, hook, origOut) != FALSE;

        DWORD prot = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot))
            return false;
        void* cur = *slot;
        while (cur != hook)
        {
            *origOut = cur;   // set before the swap, so the hook never runs with a null original
            void* prev = InterlockedCompareExchangePointer(slot, hook, cur);
            if (prev == cur)
                break;
            cur = prev;       // someone else got there first; chain onto whatever they installed
        }
        VirtualProtect(slot, sizeof(void*), prot, &prot);
        return true;
    }

    // ---------------------------------------------------------------------------------------------
    // the client's fog, as it asked for it: for the probe

    struct ClientFog
    {
        DWORD start   = F2D(0.0f);   // D3D9 defaults
        DWORD end     = F2D(1.0f);
        DWORD density = F2D(1.0f);
        DWORD color   = 0;
        bool  haveStart = false, haveEnd = false, haveDensity = false, haveColor = false;
    };

    ClientFog g_fog;

    // The fog the world is drawn with, for the lamp glow (lampglow.cpp), which is drawn after the client
    // has parked its fog for the UI (start 0, end 1). Taken from each end the client sets during the world.
    DWORD     g_worldFogStart = 0, g_worldFogEnd = 0;
    bool      g_haveWorldFog  = false;
    DWORD     g_worldFogColor = 0;          // the world's fog colour, chosen at its end (FogColourChoose)
    bool      g_haveWorldFogColor = false;

    // The world's fog colour (2026-10-17): of the colours the world drew with fog on, the one with the most
    // triangles. Until then it was the last colour the world set, but the client sets more than one: in the Deeprun
    // Tram 0x1E3564 for the tunnel and 0x5B7C6F for the models near you, and a model drawn late set the tunnel's
    // again or not, by a small turn of the camera. The fog, the clouds' fog and the water's far colour went light
    // and dark with it (the owner). With no fogged draw counted, the last colour set stays the answer.
    struct FogTally { DWORD color; unsigned tris; };
    FogTally  g_fogTally[8] = {};
    int       g_fogTallyN = 0;
    DWORD     g_lastFogColor = 0;           // the last colour the world set that was not black
    bool      g_haveLastFogColor = false;

    void FogColourDraw(DWORD color, UINT tris)
    {
        for (int i = 0; i < g_fogTallyN; ++i)
            if (g_fogTally[i].color == color)
            {
                g_fogTally[i].tris += tris;
                return;
            }
        if (g_fogTallyN < 8)
            g_fogTally[g_fogTallyN++] = { color, tris };
    }

    void FogColourChoose(bool log)
    {
        unsigned best = 0;
        for (int i = 0; i < g_fogTallyN; ++i)
            if (g_fogTally[i].tris > best)
            {
                best = g_fogTally[i].tris;
                g_worldFogColor = g_fogTally[i].color;
            }
        if (!best && g_haveLastFogColor)
            g_worldFogColor = g_lastFogColor;
        if (best || g_haveLastFogColor)
            g_haveWorldFogColor = true;
        if (log)
        {
            char text[256] = {};
            size_t n = 0;
            for (int i = 0; i < g_fogTallyN && n < sizeof(text); ++i)
                n += _snprintf_s(text + n, sizeof(text) - n, _TRUNCATE, "%s0x%06lX %u", i ? ", " : "",
                                 g_fogTally[i].color & 0xFFFFFF, g_fogTally[i].tris);
            float zone[3];
            if (LightsBand(7, zone))
                Log("fog colour: the light tables' fog band (%.3f %.3f %.3f); the game drew most with 0x%06lX, of "
                    "(triangles): %s", zone[0], zone[1], zone[2], g_worldFogColor & 0xFFFFFF,
                    g_fogTallyN ? text : "none, the last colour set");
            else
                Log("fog colour: 0x%06lX (the light tables are not read yet), of the colours drawn with fog on "
                    "(triangles): %s", g_worldFogColor & 0xFFFFFF, g_fogTallyN ? text : "none, the last colour set");
        }
        g_fogTallyN = 0;
    }


    // ---------------------------------------------------------------------------------------------
    // diagnostics
    //
    // Every change of a raw fog value is logged (up to a cap), which answers whether the client sets fog
    // per zone or per draw. The probe key logs one whole frame: each fog state set, with the draw index it
    // landed at, and how many fogged draws went through a vertex shader. Those compute their own fog
    // and may not follow FOGSTART/FOGEND at all (Model2.bls drives every M2).

    const char* FogStateName(DWORD st)
    {
        switch (st)
        {
        case D3DRS_FOGENABLE:      return "FOGENABLE";
        case D3DRS_FOGCOLOR:       return "FOGCOLOR";
        case D3DRS_FOGTABLEMODE:   return "FOGTABLEMODE";
        case D3DRS_FOGVERTEXMODE:  return "FOGVERTEXMODE";
        case D3DRS_FOGSTART:       return "FOGSTART";
        case D3DRS_FOGEND:         return "FOGEND";
        case D3DRS_FOGDENSITY:     return "FOGDENSITY";
        case D3DRS_RANGEFOGENABLE: return "RANGEFOGENABLE";
        default:                   return nullptr;
        }
    }

    bool IsFloatState(DWORD st)
    {
        return st == D3DRS_FOGSTART || st == D3DRS_FOGEND || st == D3DRS_FOGDENSITY;
    }

    struct Probe
    {
        bool     armed   = false;
        bool     active  = false;
        uint32_t draws   = 0;
        uint32_t fogged  = 0;   // FOGENABLE on
        uint32_t foggedVs = 0;  // ... with a vertex shader bound
        uint32_t fogSets = 0;
        uint32_t constSets = 0;
        uint32_t constLogs = 0;
        uint32_t boundary  = 0xFFFFFFFF;  // draw index the world ended at, for the detail window
        // After our passes (2026-09-30): with the chat hidden (/togglechat) the passes ran and did not show,
        // and the detail window ended just after them. Every later draw is counted, and each one that is not
        // alpha blended or has a pixel shader is listed: one of those could paint over the passes.
        bool     afterPass = false;
        uint32_t lateDraws = 0;
        uint32_t lateListed = 0;
    };

    Probe    g_probe;
    // The probe's whole frame in groups (2026-10-05): every draw by call, texture, blend, depth write and vertex
    // format, counted with its triangles and vertices. The detail lists only the first 300 draws and the rain is
    // drawn after them, so two probes, in rain and dry, showed no difference.
    struct DrawGroup { uint32_t count = 0, prims = 0, verts = 0; UINT w = 0, h = 0; };
    std::map<std::string, DrawGroup> g_probeGroups;
    uint64_t g_frame      = 0;
    DWORD    g_fogEnable  = 0;
    // Each distinct (state, value) the client sends is logged once. It re-sends fog many times a frame,
    // switching between the zone colour and black, so logging every change filled the cap in 5 frames.
    std::set<std::pair<DWORD, DWORD>> g_seenValues;
    void*    g_vshader    = nullptr;
    uint32_t g_frameDraws = 0;       // every draw this frame, probe or not; see hkSetTransform
    D3DMATRIX g_world     = {};      // last world/view/projection, unfiltered, for the probe's sky dump
    bool      g_skyPhase  = true;    // until the frame's first depth-writing draw (see IsCloudDraw)
    bool      g_skySunSeen = false;  // this frame's sky drew a sun or moon sprite (NoteSkySun)
    bool      g_cloudsDone = false;  // this frame's sky has had our clouds, or the game's (IsCloudDraw)
    D3DMATRIX g_viewAll   = {};
    D3DMATRIX g_projAll   = {};

    // Enough of the world drawn for a switch to 2D, a render target switch or a copy to be where it ends: 16 draws
    // ([general] minWorldDraws, against the switch the client makes at the top of the frame), or a depth-writing draw
    // outside the portrait since the frame began (g_skyPhase over). Looking up at the sky, the whole world can be a
    // dozen draws, the sky and a bird; under 16 the switch did not count, no effect was drawn that frame, and a small
    // turn of the camera made the whole screen darker or lighter as the count crossed it (2026-10-16, the owner, in
    // Westfall: "no world end found" in 591 of 775 frames).
    bool WorldBegun()
    {
        return g_frameDraws >= static_cast<uint32_t>(g_cfg.minWorldDraws) || !g_skyPhase;
    }

    UINT VertsForPrims(D3DPRIMITIVETYPE prim, UINT primCount)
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
    bool     g_lastPersp  = false;
    // The render target the world was drawn into, at its last end (by address, not held; cleared at Reset). A switch
    // into it is never the world's end (2026-10-14, the owner: a flash of all the light at each druid form change).
    // A model change has the client draw the portrait again, first, into the back buffer: then it switches to the
    // world's own target to draw the world, and with Full Screen Glow that switch was taken for the world's end.
    IDirect3DSurface9* g_worldRt = nullptr;
    bool     g_reloadDown = false;
    bool     g_probeDown  = false;
    bool     g_scanDown = false, g_upDown = false, g_dnDown = false, g_dayNightDown = false;

    void NoteFogState(DWORD st, DWORD raw, DWORD sent)
    {
        const char* name = FogStateName(st);
        if (!name)
            return;

        if (g_probe.active)
        {
            g_probe.fogSets++;
            if (IsFloatState(st))
                Log("  [draw %4u] %-14s client=%.3f sent=%.3f", g_probe.draws, name, D2F(raw), D2F(sent));
            else
                Log("  [draw %4u] %-14s client=0x%08X sent=0x%08X", g_probe.draws, name, raw, sent);
        }

        if (g_seenValues.size() < 300 && g_seenValues.insert({ st, raw }).second)
        {
            if (IsFloatState(st))
                Log("fog value %-14s %.3f (sent %.3f), frame %llu", name, D2F(raw), D2F(sent), g_frame);
            else
                Log("fog value %-14s 0x%08X (sent 0x%08X), frame %llu", name, raw, sent, g_frame);
        }
    }

    // ---------------------------------------------------------------------------------------------
    // hooks

    using PresentFn      = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
    using ResetFn        = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
    using SetRSFn        = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD);
    using SetVSFn        = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
    using SetPSFn        = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
    using DrawPrimFn     = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
    using DrawIdxPrimFn  = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
    using DrawPrimUPFn   = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
    using DrawIdxPrimUPFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT,
                                                        const void*, D3DFORMAT, const void*, UINT);

    PresentFn       g_oPresent       = nullptr;

    using BeginSceneFn  = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*);
    BeginSceneFn    g_oBeginScene    = nullptr;

    using SetDSFn       = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*);
    SetDSFn         g_oSetDS         = nullptr;
    ResetFn         g_oReset         = nullptr;
    SetRSFn         g_oSetRS         = nullptr;
    SetVSFn         g_oSetVS         = nullptr;
    SetPSFn         g_oSetPS         = nullptr;
    DrawPrimFn      g_oDrawPrim      = nullptr;
    DrawIdxPrimFn   g_oDrawIdxPrim   = nullptr;
    bool               g_hookTiming = false;   // BenchTiming(), read once a frame at BeginScene (HookTimer)
    unsigned long long g_fwdTicks = 0;         // a running sum of the client's draws as passed on (HookTimer)
    DrawPrimUPFn    g_oDrawPrimUP    = nullptr;
    DrawIdxPrimUPFn g_oDrawIdxPrimUP = nullptr;

    using SetVSConstFFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);
    SetVSConstFFn   g_oSetVSConstF   = nullptr;

    using SetTransformFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DTRANSFORMSTATETYPE, const D3DMATRIX*);
    SetTransformFn  g_oSetTransform  = nullptr;

    using SetLightFn    = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DLIGHT9*);
    using LightEnableFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, BOOL);
    SetLightFn      g_oSetLight      = nullptr;
    LightEnableFn   g_oLightEnable   = nullptr;

    // State hooks the spell layer's shadow needs (spellabove.cpp, SpellAboveShadow*). Each mirrors the call
    // into the shadow and forwards it, so classifying a draw reads the state from memory instead of asking
    // the device for ~170 values.
    using SetTexFn      = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
    using SetTSSFn      = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, D3DTEXTURESTAGESTATETYPE, DWORD);
    using SetSampFn     = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
    using SetFVFFn      = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD);
    using SetDeclFn     = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*);
    using SetPSConstFFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);
    using SetStreamFn   = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT);
    using SetIndicesFn  = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DIndexBuffer9*);
    using SetVpFn       = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
    using MulTransformFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DTRANSFORMSTATETYPE, const D3DMATRIX*);
    using SBApplyFn     = HRESULT(STDMETHODCALLTYPE*)(IDirect3DStateBlock9*);
    SetTexFn        g_oSetTex        = nullptr;
    SetTSSFn        g_oSetTSS        = nullptr;
    SetSampFn       g_oSetSamp       = nullptr;
    SetFVFFn        g_oSetFVF        = nullptr;
    SetDeclFn       g_oSetDecl       = nullptr;
    SetPSConstFFn   g_oSetPSConstF   = nullptr;
    SetStreamFn     g_oSetStream     = nullptr;
    SetIndicesFn    g_oSetIndices    = nullptr;
    SetVpFn         g_oSetVp         = nullptr;
    MulTransformFn  g_oMulTransform  = nullptr;
    SBApplyFn       g_oSBApply       = nullptr;

    using SetRTFn       = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
    using StretchRectFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*,
                                                      IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE);
    SetRTFn         g_oSetRT         = nullptr;

    StretchRectFn   g_oStretchRect   = nullptr;
    bool            g_inPass         = false;   // our own passes: their calls stay out of the mirrors and the probe

    // ---------------------------------------------------------------------------------------------
    // vertex shader dumps
    //
    // M2s (trees, doodads, every character) draw through the client's Model2 vertex shaders, which write
    // oFog themselves from c30: mad r.w, viewZ, c30.x, c30.y, with c30.x = -1/(end-start) and
    // c30.y = end/(end-start). Each shader is disassembled and logged once, so a different client build can
    // be checked from one log. The probe key logs the small constant uploads of one frame (bone palettes
    // are large, so uploads of more than 4 registers are only counted).

    std::set<void*> g_dumpedShaders;

    void DumpShader(IDirect3DVertexShader9* sh)
    {
        if (!sh || g_dumpedShaders.size() >= 32 || !g_dumpedShaders.insert(sh).second)
            return;

        UINT size = 0;
        if (FAILED(sh->lpVtbl->GetFunction(sh, nullptr, &size)) || !size)
        {
            Log("vertex shader %p: GetFunction gave nothing", sh);
            return;
        }
        std::vector<uint8_t> code(size);
        if (FAILED(sh->lpVtbl->GetFunction(sh, code.data(), &size)))
            return;

        static auto disasm = reinterpret_cast<PFN_D3DDisassemble>(CompilerProc("D3DDisassemble"));

        OgBlob* text = nullptr;
        if (!disasm || FAILED(disasm(code.data(), size, 0, nullptr, &text)) || !text)
        {
            Log("vertex shader %p: %u bytes, could not disassemble", sh, size);
            return;
        }
        Log("=== vertex shader %p (%u bytes), first bound at frame %llu ===\n%s=== end %p ===",
            sh, size, g_frame, static_cast<const char*>(text->lpVtbl->GetBufferPointer(text)), sh);
        text->lpVtbl->Release(text);
    }


    HRESULT STDMETHODCALLTYPE hkSetVertexShaderConstantF(IDirect3DDevice9* dev, UINT reg, const float* data,
                                                         UINT count)
    {
        SpellAboveShadowVSConst(reg, data, count);   // the shadow sees every upload, our passes' too
        if (g_inPass)
            return g_oSetVSConstF(dev, reg, data, count);   // our own passes: no fog remap, no recording
        RecordConstants(reg, data, count);
        SpellsNoteConstants(reg + count);   // how many a held draw's state must keep
        GrassConstants(reg, data, count);   // the client's values, put back after each grass draw
        LampsConstants(reg, data, count);
        if (g_probe.active && data)
        {
            g_probe.constSets++;
            if (count <= 4 && g_probe.constLogs < 400)
            {
                g_probe.constLogs++;
                for (UINT i = 0; i < count; ++i)
                    Log("  [draw %4u] vs=%p c%-3u = %12.4f %12.4f %12.4f %12.4f", g_probe.draws, g_vshader,
                        reg + i, data[4 * i], data[4 * i + 1], data[4 * i + 2], data[4 * i + 3]);
            }
        }

        return g_oSetVSConstF(dev, reg, data, count);
    }

    bool               g_worldEnded = false;    // the world finished drawing this frame
    std::unordered_set<void*> g_waterPs;        // the client's water pixel shaders (IsWaterDraw)
    unsigned g_seeThroughDraws = 0, g_seeThroughLast = 0;   // IsSeeThroughModel's draws this frame, and last frame
    unsigned g_depthOnlySkipped = 0, g_depthOnlyLast = 0;   // IsDepthOnlyModel's, the same way
    // A stealthed unit's draws this frame (DepthScratchBegin): 0 none yet, 1 its depth passes, 2 its colour passes
    // and layers. The client draws all of a unit's depth passes, then its colour passes, each followed by a
    // layer blended without depth writes (+DDDDDC+CCCC, 2026-10-04: the layers came between and were drawn
    // against the world's depth, over each other). The world's depth is copied into the scratch afresh only at
    // a depth pass after anything else: a new unit.
    int      g_stealthPass = 0;
    char     g_stealthOrder[64] = "", g_stealthOrderLast[64] = "";   // the probe: D depth, C colour, + a copy
    int      g_stealthOrderLen = 0;
    unsigned g_scratchDraws = 0, g_scratchLast = 0;          // draws into the scratch, this frame and last
    bool     g_ownFaded = false;   // the camera within [depth] seeThroughNear of your character (hkBeginScene)
    float    g_ownDist  = 1e9f;    // ... how far, in yards
    bool     g_ownMounted = false; // ... and whether you ride a mount: [depth] seeThroughNearMounted applies

    // The order of the world's draws, for one frame after each probe (2026-09-30): can our fog go in before
    // the blended draws? Grass drawn blended leaves the sky's depth behind it, and the fog painted full
    // horizon fog over every blade on the skyline. Runs of: O depth-writing, B blended without depth writes,
    // W blended with depth writes, N neither.
    bool        g_orderArm = false, g_orderRec = false;
    bool        g_benchArmed = false;   // /atmos bench: started at the next Present (PollKeys), which has the device
    std::string g_orderRuns;
    char        g_orderLast = 0;
    unsigned    g_orderRun = 0, g_orderIndex = 0, g_orderFirstB = 0, g_orderOAfterB = 0;
    std::string g_orderAfter;   // the first depth-writing draws after the first blended one
    std::vector<std::string> g_orderBlendedList;   // the last blended fixed-function draws: the water, the wake
    unsigned    g_orderBCount = 0;
    std::vector<std::string> g_orderModels;   // the last model draws of the frame, with colour and depth state

    void OrderFlush()
    {
        if (g_orderRun)
        {
            char t[24];
            snprintf(t, sizeof(t), "%s%c%u", g_orderRuns.empty() ? "" : " ", g_orderLast, g_orderRun);
            if (g_orderRuns.size() < 1500)
                g_orderRuns += t;
        }
        g_orderRun = 0;
    }

    void NoteOrder(IDirect3DDevice9* dev, const char* call, UINT pc, UINT nv)
    {
        if (!g_orderRec || g_inPass || g_skyPhase || g_worldEnded)
            return;
        DWORD blend = 0, zwrite = 0, atest = 0;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &atest);
        const char k = zwrite ? (blend ? 'W' : 'O') : (blend ? 'B' : 'N');
        ++g_orderIndex;
        if (k == 'B' && !g_orderFirstB)
            g_orderFirstB = g_orderIndex;
        // The blended draws that write no depth, each: the water is among them, and the fog cannot see it.
        // Every model draw, last 30 kept: a stealthed unit is drawn in two passes (2026-09-30).
        if (g_vshader)
        {
            DWORD cw = 0, zf = 0, ze = 0, src = 0, dst = 0;
            dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE, &cw);
            dev->lpVtbl->GetRenderState(dev, D3DRS_ZFUNC, &zf);
            dev->lpVtbl->GetRenderState(dev, D3DRS_ZENABLE, &ze);
            dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &src);
            dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
            IDirect3DBaseTexture9* tex = nullptr;
            dev->lpVtbl->GetTexture(dev, 0, &tex);
            char t[200];
            snprintf(t, sizeof(t), "[#%u %c %up %uv tex %p colour 0x%X ztest %u func %u zwrite %u blend %u %u/%u%s]",
                     g_orderIndex, k, pc, nv, tex, cw, ze, zf, zwrite, blend, src, dst, atest ? " atest" : "");
            if (tex) tex->lpVtbl->Release(tex);
            g_orderModels.push_back(t);
            if (g_orderModels.size() > 30)
                g_orderModels.erase(g_orderModels.begin());
        }
        // The last 30 are kept (2026-10-02): the game's wake on the water is among the few drawn after it, and
        // the first 20 were all buildings.
        if ((k == 'B' || k == 'W') && !g_vshader)
        {
            ++g_orderBCount;
            DWORD src = 0, dst = 0, fvf = 0, fog = 0;
            dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &src);
            dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
            dev->lpVtbl->GetRenderState(dev, D3DRS_FOGENABLE, &fog);
            dev->lpVtbl->GetFVF(dev, &fvf);
            IDirect3DBaseTexture9* tex = nullptr;
            dev->lpVtbl->GetTexture(dev, 0, &tex);
            IDirect3DPixelShader9* ps = nullptr;
            dev->lpVtbl->GetPixelShader(dev, &ps);
            char t[260];
            snprintf(t, sizeof(t), " [#%u %c %s %up %uv%s ps %p tex %p fvf 0x%X blend %u/%u%s%s world (%.0f %.0f %.0f)]",
                     g_orderIndex, k, call, pc, nv, g_vshader ? " vs" : " ff", ps, tex, fvf, src, dst, fog ? " fog" : "",
                     atest ? " atest" : "",
                     g_world.m[3][0], g_world.m[3][1], g_world.m[3][2]);
            g_orderBlendedList.push_back(t);
            if (g_orderBlendedList.size() > 30)
                g_orderBlendedList.erase(g_orderBlendedList.begin());
            if (tex) tex->lpVtbl->Release(tex);
            if (ps) ps->lpVtbl->Release(ps);
        }
        if (zwrite && g_orderFirstB)
        {
            ++g_orderOAfterB;
            if (g_orderOAfterB <= 12)
            {
                char t[120];
                snprintf(t, sizeof(t), " [#%u %s %up %uv%s%s%s]", g_orderIndex, call, pc, nv, g_vshader ? " vs" : " ff",
                         atest ? " atest" : "", blend ? " blend" : "");
                g_orderAfter += t;
            }
        }
        if (k != g_orderLast)
        {
            OrderFlush();
            g_orderLast = k;
        }
        ++g_orderRun;
    }
    bool               g_volumePending = false; // the map is ready; the light waits for the first UI draw

    // The game's additive draws held until the world ends (spells.cpp): then the sun shadows, the fog's shade
    // and the night's darkness (LampGlowDraw) go on the world first, and the held spells over them. Not with a
    // debug view of the shadows, the light, the fog or the lamps: those are drawn whole where they were.
    bool g_earlyDone = false;   // the shade went on at the world's end this frame; the light waits for FireRays
    bool EarlyPasses()
    {
        return g_cfg.master && g_cfg.spellsOnTop && VolumeActive() && !g_cfg.sunShadows.debug && !g_cfg.volume.debug &&
               !(g_cfg.fog.enabled && g_cfg.fog.debug) && !g_cfg.lamps.debug;
    }
    // The held draws drawn now (spells.cpp), with the passes' flag up: the first flush records a state block through
    // the device's setters, which the hooks must pass straight on.
    void FlushSpells(IDirect3DDevice9* dev, SpellFlush why)
    {
        if (!SpellsPending())
            return;
        if (g_probe.active)
            Log("  [draw %4u] SPELLS FLUSH  %u held draws drawn, cause %d", g_probe.draws, SpellsPendingCount(),
                static_cast<int>(why));
        const bool was = g_inPass;
        g_inPass = true;
        SpellsFlush(dev, why);
        g_inPass = was;
    }
    bool HoldsSpells(IDirect3DDevice9* dev)
    {
        return !g_inPass && !g_skyPhase && !g_worldEnded && g_lastPersp && EarlyPasses() && SpellsIsAdditive(dev);
    }

    // The world has finished drawing: depth and the shadow map go in now, with the world's render target
    // and depth buffer still bound. The light itself waits for the rays' place before the UI (FireRays):
    // drawn here, it went through the client's Full Screen Glow, which blooms a small copy of the screen,
    // and the light through the leaves was too fine for it. The bloom came out different at every step, and
    // the pattern of light through a tree re-formed as you walked.
    void WorldEnded(IDirect3DDevice9* dev, const char* why)
    {
        if (g_worldEnded)
            return;
        g_worldEnded = true;
        FogColourChoose(g_probe.active);
        {
            IDirect3DSurface9* rt = nullptr;
            dev->lpVtbl->GetRenderTarget(dev, 0, &rt);
            g_worldRt = rt;
            if (rt) rt->lpVtbl->Release(rt);
        }
        g_inPass = true;
        g_seeThroughLast = g_seeThroughDraws;
        g_seeThroughDraws = 0;
        g_scratchLast = g_scratchDraws;
        g_scratchDraws = 0;
        g_stealthPass = 0;
        memcpy(g_stealthOrderLast, g_stealthOrder, sizeof(g_stealthOrder));
        g_stealthOrder[0] = 0;
        g_stealthOrderLen = 0;
        g_depthOnlyLast = g_depthOnlySkipped;
        g_depthOnlySkipped = 0;
        if (g_orderRec)
        {
            OrderFlush();
            Log("order: the world's %u draws, the first blended one at #%u, %u depth-writing draws after it. Runs "
                "(O depth writes, B blended, W both, N neither): %s", g_orderIndex, g_orderFirstB, g_orderOAfterB,
                g_orderRuns.c_str());
            if (!g_orderAfter.empty())
                Log("order: the first depth-writing draws after it:%s", g_orderAfter.c_str());
            if (!g_orderBlendedList.empty())
            {
                std::string all;
                for (const std::string& b : g_orderBlendedList)
                    all += b;
                Log("order: %u blended fixed-function draws (B no depth writes, W with), the last 30:%s", g_orderBCount,
                    all.c_str());
            }
            for (const std::string& m : g_orderModels)
                Log("order: model draw %s", m.c_str());
            g_orderRec = false;
        }
        if (g_orderArm)
        {
            g_orderArm = false;
            g_orderRec = true;
            g_orderRuns.clear();
            g_orderAfter.clear();
            g_orderBlendedList.clear();
            g_orderModels.clear();
            g_orderBCount = 0;
            g_orderLast = 0;
            g_orderRun = g_orderIndex = g_orderFirstB = g_orderOAfterB = 0;
        }
        WaterWorldEnded(dev);                   // the water's textures off, before the mask is built into one
        BenchSectionBegin(dev, kBenchMask);
        BodyMarkWorldEnded(dev);               // the body mask, from the stencil, before anything is rebound
        DepthWorldEnded(dev, VolumeActive());   // a multisampled depth buffer is resolved only for the pass
        BenchSectionEnd(dev, kBenchMask, true);
        if (VolumeLightActive())     // the map costs more than the light does; it is only for the light
        {
            BenchSectionBegin(dev, kBenchShadow);
            ShadowWorldEnded(dev);
            BenchSectionEnd(dev, kBenchShadow, true);
            g_volumePending = true;
        }
        else
        {
            if (VolumeActive())      // the fog alone: the world camera, and no map
            {
                ShadowVotesEnded();
                g_volumePending = true;
            }
            ShadowNoReplay();        // so the cost report does not keep showing the last one
        }
        LampsWorldEnded();
        g_earlyDone = false;
        if (g_volumePending && EarlyPasses())
        {
            // The shade on the world (the sun shadows, the world through the fog, the night's darkness and the
            // lamps), before the held additive draws. Over the whole target: with Full Screen Glow off the world
            // ends at the switch to 2D, and the client may have set the UI's viewport already (see FireRays).
            D3DVIEWPORT9 oldVp = {};
            const bool haveVp = SUCCEEDED(dev->lpVtbl->GetViewport(dev, &oldVp));
            IDirect3DSurface9* rt = nullptr;
            dev->lpVtbl->GetRenderTarget(dev, 0, &rt);
            if (rt)
            {
                D3DSURFACE_DESC rd = {};
                rt->lpVtbl->GetDesc(rt, &rd);
                const D3DVIEWPORT9 full = { 0, 0, rd.Width, rd.Height, 0.0f, 1.0f };
                dev->lpVtbl->SetViewport(dev, &full);
                rt->lpVtbl->Release(rt);
            }
            BenchSectionBegin(dev, kBenchSunShadows);
            const bool shaded = SunShadowsDraw(dev);
            BenchSectionEnd(dev, kBenchSunShadows, shaded);
            BenchSectionBegin(dev, kBenchVolume);
            const bool fogged = VolumeDrawShade(dev);
            BenchSectionEnd(dev, kBenchVolume, fogged);
            BenchSectionBegin(dev, kBenchLamps);
            const bool lamps = LampGlowDraw(dev);
            BenchSectionEnd(dev, kBenchLamps, lamps);
            if (haveVp)
                dev->lpVtbl->SetViewport(dev, &oldVp);
            g_earlyDone = true;
            static unsigned earlyLogged = 0;
            if (earlyLogged < 3)
            {
                ++earlyLogged;
                Log("spells: early passes at the world's end (%s): sun shadows %d, fog shade %d, lamps/darkness %d",
                    why, shaded ? 1 : 0, fogged ? 1 : 0, lamps ? 1 : 0);
            }
        }
        FlushSpells(dev, kSpellsAtWorldEnd);
        g_inPass = false;
        if (g_probe.active)
        {
            char sp[400];
            SpellsFrameText(sp, sizeof(sp));
            Log("  %s; this frame the shade went on at the world's end: %s", sp, g_earlyDone ? "yes" : "no");
            Log("  [draw %4u] WORLD END      %s", g_probe.draws, why);
            g_probe.boundary = g_probe.draws;
        }
    }

    // Rays placement. hkSetTransform finds where the world ends (the first switch to a non-perspective
    // projection), but that switch only ARMS the pass. With Full Screen Glow on (ffxGlow, the default) the
    // world is drawn into an off-screen texture, not the back buffer; after the switch the client
    // downsamples and blurs it, then draws world + glow onto the back buffer in one full-screen,
    // pixel-shaded, unblended draw that replaces whatever was there. Rays drawn at the switch read a back
    // buffer holding no world yet and were then painted over. So the pass fires immediately before the
    // first draw that goes to the back buffer with no pixel shader bound: the first UI draw, with glow on
    // or off. A probe showed both:
    //
    //   glow on:  world -> RT A | switch | glow passes into small RTs | composite to BB (ps) | UI (no ps)
    //   glow off: world -> BB   | switch | UI (no ps)
    bool               g_raysArmed = false;
    bool               g_raysDone  = false;
    IDirect3DSurface9* g_bbArmed   = nullptr;   // the back buffer when armed; compared, never dereferenced
    // Where the passes ran in ordinary frames since the last probe (2026-09-30): with the chat hidden they
    // stopped showing, and a probe frame showed them drawn. Logged when a probe opens.
    uint32_t g_placeFrames = 0, g_placeUi = 0, g_placePresent = 0, g_placeUnarmed = 0, g_placeNoWorld = 0;

    void FireRays(IDirect3DDevice9* dev, const char* where)
    {
        g_raysArmed = false;
        g_raysDone  = true;
        g_inPass = true;
        // The whole back buffer (2026-09-30). The passes run just before the first UI draw, with the state the
        // client set for it, viewport included. With the chat hidden (/togglechat) that first draw is the
        // player's portrait, and its viewport is the portrait's box: every pass was drawn inside it and none
        // showed on screen. A probe did not see it, since its read-backs set a target of their own.
        D3DVIEWPORT9 oldVp = {};
        const bool haveVp = SUCCEEDED(dev->lpVtbl->GetViewport(dev, &oldVp));
        {
            IDirect3DSurface9* rt = nullptr;
            dev->lpVtbl->GetRenderTarget(dev, 0, &rt);
            if (rt)
            {
                D3DSURFACE_DESC rd = {};
                rt->lpVtbl->GetDesc(rt, &rd);
                const D3DVIEWPORT9 full = { 0, 0, rd.Width, rd.Height, 0.0f, 1.0f };
                if (g_probe.active && haveVp)
                    Log("  [draw %4u] VIEWPORT       the client's (%lu %lu %lu x %lu), the target %u x %u",
                        g_probe.draws, oldVp.X, oldVp.Y, oldVp.Width, oldVp.Height, rd.Width, rd.Height);
                dev->lpVtbl->SetViewport(dev, &full);
                rt->lpVtbl->Release(rt);
            }
        }
        if (g_volumePending)
        {
            // The light first: the rays streak what is bright on screen, and the light was part of that
            // when it was drawn with the world.
            g_volumePending = false;
            if (g_earlyDone)
            {
                // The sun shadows, the fog's shade, the night's darkness and the lamps went on at the world's
                // end, before the held spells (spells.cpp). Only the sun's light in the fog is left.
                BenchSectionBegin(dev, kBenchVolume);
                const bool drawn = VolumeDrawLight(dev);
                BenchSectionEnd(dev, kBenchVolume, drawn);
            }
            else
            {
                // The shade first: it darkens surfaces, and the light in the air goes over it.
                BenchSectionBegin(dev, kBenchSunShadows);
                const bool shaded = SunShadowsDraw(dev);
                // A sun shadow debug view is shown alone: fog, light and lamps drawn over it made every
                // object a grey shape by its depth, which read as part of the view.
                const bool shadowDebug = shaded && g_cfg.sunShadows.debug != 0;
                BenchSectionEnd(dev, kBenchSunShadows, shaded);
                BenchSectionBegin(dev, kBenchVolume);
                const bool drawn = !shadowDebug && VolumeDraw(dev);
                BenchSectionEnd(dev, kBenchVolume, drawn);
                // The fog around lamps, which reads the same depth and camera, and draws at night too.
                BenchSectionBegin(dev, kBenchLamps);
                const bool lamps = !shadowDebug && LampGlowDraw(dev);
                BenchSectionEnd(dev, kBenchLamps, lamps);
            }
        }
        BenchSectionBegin(dev, kBenchRays);
        const bool ran = RaysBeforeUI(dev);
        BenchSectionEnd(dev, kBenchRays, ran);
        // The lighthouses (beacon.cpp): light in the air, before the saturation so it takes the world's colour.
        BenchSectionBegin(dev, kBenchBeacon);
        BeaconDraw(dev);
        BenchSectionEnd(dev, kBenchBeacon, true);
        // The saturation last, over the whole world with the rays and the light in it (grade.cpp).
        BenchSectionBegin(dev, kBenchGrade);
        const bool graded = GradeBeforeUI(dev);
        BenchSectionEnd(dev, kBenchGrade, graded);
        if (graded && g_probe.active)
            Log("  [draw %4u] SATURATION     x %.2f", g_probe.draws, GradeSaturationNow());
        // The sun's dots last, over everything ([sun] debug, sundot.cpp).
        SunDotDraw(dev);
        if (haveVp)
            dev->lpVtbl->SetViewport(dev, &oldVp);
        g_inPass = false;
        if (ran && g_probe.active)
            Log("  [draw %4u] RAYS PASS      %s", g_probe.draws, where);
        if (g_probe.active)
        {
            Log("  [draw %4u] PASSES DONE    %s", g_probe.draws, where);
            g_probe.afterPass = true;
        }
    }

    // Called before every draw is forwarded; does nothing unless armed.
    void MaybeFireRays(IDirect3DDevice9* dev)
    {
        if (!g_raysArmed || g_inPass)
            return;
        IDirect3DSurface9*     rt = nullptr;
        IDirect3DPixelShader9* ps = nullptr;
        dev->lpVtbl->GetRenderTarget(dev, 0, &rt);
        dev->lpVtbl->GetPixelShader(dev, &ps);
        const bool firstUiDraw = rt && rt == g_bbArmed && !ps;
        if (rt) rt->lpVtbl->Release(rt);
        if (ps) ps->lpVtbl->Release(ps);
        if (firstUiDraw)
            FireRays(dev, "before the first UI draw");
    }

    // The game's fog as the client set it last.
    void LogFog(const char* why)
    {
        Log("--- %s: the game's fog: start %.1f, end %.1f, colour 0x%06X ---", why, D2F(g_fog.start),
            D2F(g_fog.end), g_fog.color & 0xFFFFFF);
    }

    // ---------------------------------------------------------------------------------------------
    // The probe's lines to the clipboard (2026-10-07, the owner): everything the log got from the probe's start
    // until the client report has ended and the lamps' window has closed. The report is written by its own thread
    // when it is done, and the lamps take kWindow frames, so the copy waits for both, 15 s at most.

    struct ProbeClip
    {
        bool     pending = false;
        LONGLONG offset  = 0;     // the log's size when the probe started
        double   start   = 0.0;
        double   nextLook = 0.0;
    };
    ProbeClip g_clip;

    LONGLONG LogSize()
    {
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        if (!GetFileAttributesExW(g_logPath, GetFileExInfoStandard, &fa))
            return 0;
        return (static_cast<LONGLONG>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
    }

    void ProbeClipStart()
    {
        Guard g;
        g_clip.pending  = true;
        g_clip.offset   = LogSize();
        g_clip.start    = Now();
        g_clip.nextLook = g_clip.start + 0.5;
    }

    bool ToClipboard(const std::string& text)
    {
        std::wstring wide;
        wide.reserve(text.size() + text.size() / 32);
        for (char c : text)
        {
            if (c == '\n')
                wide += L'\r';
            wide += static_cast<wchar_t>(static_cast<unsigned char>(c));
        }
        if (!OpenClipboard(nullptr))
            return false;
        bool ok = false;
        EmptyClipboard();
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (wide.size() + 1) * sizeof(wchar_t));
        if (mem)
        {
            memcpy(GlobalLock(mem), wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
            if (!ok)
                GlobalFree(mem);
        }
        CloseClipboard();
        return ok;
    }

    void ProbeClipTick()
    {
        if (!g_clip.pending)
            return;
        const double now = Now();
        if (now < g_clip.nextLook)
            return;
        g_clip.nextLook = now + 0.5;
        std::string text;
        {
            Guard g;
            FILE* f = nullptr;
            if (_wfopen_s(&f, g_logPath, L"rb") != 0 || !f)
                return;
            _fseeki64(f, g_clip.offset, SEEK_SET);
            char chunk[65536];
            size_t n;
            while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0)
                text.append(chunk, n);
            fclose(f);
        }
        const bool done = !LampsActive() && text.find("=== end of client report") != std::string::npos;
        if (!done && now - g_clip.start < 15.0)
            return;
        g_clip.pending = false;
        const size_t lines = static_cast<size_t>(std::count(text.begin(), text.end(), '\n'));
        char notice[160];
        if (ToClipboard(text))
            snprintf(notice, sizeof(notice), "Probe copied to the clipboard: %u lines%s.", static_cast<unsigned>(lines),
                     done ? "" : " (not complete after 15 s)");
        else
            snprintf(notice, sizeof(notice), "Probe not copied: the clipboard is in use (%lu).", GetLastError());
        CVarsNotice(notice);
    }

    // Keys only count while the client has focus, so typing F11 into another window does nothing here.
    bool ClientFocused()
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        return pid == GetCurrentProcessId();
    }

    // The time of day's keys, as comfytime had them.
    void PollTimeKeys(bool focused)
    {
        auto down = [focused](int vk) { return focused && (GetAsyncKeyState(vk) & 0x8000) != 0; };
        const bool ctrl = down(VK_CONTROL);

        const bool dayNight = down(g_cfg.dayNightKey);
        if (dayNight && !g_dayNightDown && ctrl)
            TimeToggleDayNight();
        g_dayNightDown = dayNight;

        const bool scan = down(g_cfg.scanKey);
        if (scan && !g_scanDown && ctrl)
            TimeScanStart();
        g_scanDown = scan;

        // A press moves the time one step; holding the key keeps it moving, after a short wait so a
        // single tap stays a single step.
        const bool up = ctrl && down(VK_PRIOR);
        const bool dn = ctrl && down(VK_NEXT);
        const double now = Now();
        static double heldSince = 0.0, lastRepeat = 0.0;
        constexpr double kHoldWait    = 0.35;   // seconds before a held key starts repeating
        constexpr double kRepeatEvery = 0.03;   // seconds between steps while held
        if ((up && !g_upDown) || (dn && !g_dnDown))
        {
            TimeStep(up ? +g_cfg.time.step : -g_cfg.time.step);
            heldSince = now;
            lastRepeat = now;
        }
        else if ((up || dn) && now - heldSince > kHoldWait && now - lastRepeat >= kRepeatEvery)
        {
            TimeStep(up ? +g_cfg.time.step : -g_cfg.time.step);
            lastRepeat = now;
        }
        g_upDown = up;
        g_dnDown = dn;
    }

    void PollKeys(IDirect3DDevice9* dev)
    {
        // [general] hotkeys (2026-10-07): the keys below are read from the keyboard, past the game's own key
        // bindings, so a player could not unbind them. They are off unless the debug panel's Developer keys box
        // is ticked. Key Bindings > ComfyAtmosphere has every action, on keys the player chooses.
        const bool focused = g_cfg.hotkeys && ClientFocused();

        const bool reload = focused && (GetAsyncKeyState(g_cfg.reloadKey) & 0x8000) != 0;
        if (reload && !g_reloadDown)
        {
            // Any of these changes what the benchmark measures. A plain reload rebuilds the settings from
            // the ini, so the benchmark has nothing to put back.
            const bool plain = !(GetAsyncKeyState(VK_MENU) & 0x8000) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000);
            BenchCancel("F11", !plain);
            if (GetAsyncKeyState(VK_CONTROL) & 0x8000)
            {
                RaysToggle();
            }
            else if (GetAsyncKeyState(VK_MENU) & 0x8000)
            {
                VolumeToggle();
            }
            else
            {
                LoadSettings(g_iniPath);
                CVarsAfterLoad();
                RaysReload();
                TimeReload();
                LogFog("reloaded");
            }
        }
        g_reloadDown = reload;

        const bool probe = focused && (GetAsyncKeyState(g_cfg.probeKey) & 0x8000) != 0;
        // Ctrl+F12 is the clock search (PollTimeKeys). Alt+F12 runs the benchmark; a plain press takes a probe.
        if (probe && !g_probeDown && !(GetAsyncKeyState(VK_CONTROL) & 0x8000))
        {
            if (GetAsyncKeyState(VK_MENU) & 0x8000)
            {
                BenchStart(dev);
            }
            else
            {
                g_probe.armed = true;
                ProbeClipStart();
                ReportStart("F12");
                CVarsNotice("Probe taken. The frame goes to Logs\\comfyatmos.log. Stand still for a second while the lamps are logged.");
            }
        }
        g_probeDown = probe;
        PollTimeKeys(focused);
        if (g_benchArmed)
        {
            g_benchArmed = false;
            BenchStart(dev);
        }
    }

    // The client can let its device go and make a new one, with no Reset: measured on 2026-09-25, changing
    // the resolution between 1080p and 1440p did it, with no `device reset` line. The hooks sit in DXVK's
    // shared vtable, so they carry on for the new device, but everything made on the old one stayed in use:
    // the shadow cache's buffers, the depth stand-ins, the light's targets and the state blocks. Used on the
    // new device, they drew the font texture over the whole screen, and in one run WoW stopped with
    // ERROR #124 (SMem3: pointer does not refer to a valid allocated block). All of it is released here,
    // as a Reset releases it. The objects we hold keep the old device alive until then, so its address
    // cannot come back as the new one's.
    IDirect3DDevice9* g_seenDev = nullptr;   // compared only; not referenced

    void CheckDevice(IDirect3DDevice9* dev)
    {
        if (dev == g_seenDev)
            return;
        if (g_seenDev)
        {
            Log("device changed from %p to %p: everything made on the old one is released", g_seenDev, dev);
            DepthReset(nullptr);   // nothing is called on the old device
            ShadowReset();
            VolumeReset();
            RaysReset();
            CoverReset();
            BenchReset();
            LampsReset();
            LampGlowReset();
            SpellAboveReset();
            SunShadowsReset();
            BodyMaskReset();
            TerrainShadeReset();
            SpellsDrop();
            GameGlowReset();
            WaterReset();
            GradeReset();
        SunDotReset();
            CloudsReset();
            ForgetMistTextures();
            BeaconReset();
            GrassReset();
            MapTerrainRelease();
            g_waterPs.clear();
            g_fog       = ClientFog();
            g_haveWorldFog = false;
            g_haveWorldFogColor = false;
            g_haveLastFogColor = false;
            g_fogTallyN = 0;
            g_fogEnable = 0;
            g_vshader   = nullptr;
            g_worldRt   = nullptr;
            g_worldEnded     = false;
            g_volumePending  = false;
            g_raysArmed      = false;
            g_raysDone       = false;
            SpellAboveShadowInvalidate(3);   // the new device's state is not the old one's: resync on next capture
        }
        g_seenDev = dev;
        ReportDevice(dev);
    }

    // The first call of a frame's rendering: the readable depth buffer goes in, and the shadow
    // recording opens.
    HRESULT STDMETHODCALLTYPE hkBeginScene(IDirect3DDevice9* dev)
    {
        // The chosen time first: the last chance to put it in place before the sky is drawn, and before the sun
        // and the night read the clock.
        TimeApply("BeginScene");
        CheckDevice(dev);
        if (!g_inPass)
        {
            // [depth] seeThroughNear: the camera this near your character means the client may be fading it.
            // On a ship the player is not read (ClientPlayer), so this is left off, as before.
            float cam[3], pl[3];
            bool onShip = false;
            g_ownDist = ClientCamera(cam) && ClientPlayer(pl, &onShip) && !onShip
                ? sqrtf((cam[0] - pl[0]) * (cam[0] - pl[0]) + (cam[1] - pl[1]) * (cam[1] - pl[1]) +
                        (cam[2] - pl[2]) * (cam[2] - pl[2]))
                : 1e9f;
            bool mounted = false;
            g_ownMounted = ClientPlayerMounted(mounted) && mounted;
            g_ownFaded = g_ownDist < (g_ownMounted ? g_cfg.depth.seeThroughNearMounted : g_cfg.depth.seeThroughNear);
            g_hookTiming = BenchTiming();
            BenchFrameBegin(dev);
            DepthBeginScene(dev);
            if (!g_worldEnded)
            {
                ShadowSetPhase(VolumeLightActive(), VolumeActive());
                LampsSetTracking(LampGlowWantsLights());
            }
        }
        return g_oBeginScene(dev);
    }

    // The client binding a depth buffer: hand the device our readable stand-in instead (depth.cpp).
    HRESULT STDMETHODCALLTYPE hkSetDepthStencilSurface(IDirect3DDevice9* dev, IDirect3DSurface9* s)
    {
        CheckDevice(dev);
        if (!g_inPass)
            FlushSpells(dev, kSpellsTarget);
        return g_oSetDS(dev, g_inPass ? s : DepthSubstitute(dev, s));
    }

    // The hot reload (2026-10-09). comfyhot.dll (tools\wow-test-tool, test clients only) loads a copy of this DLL,
    // and when a new build lands it asks the old copy to let go (ComfyHotDetach) before it loads the new one. The
    // detach runs at Present, on the render thread, so none of our hooks is running: each slot gets back what it
    // held before us, the grass patch comes out of the client's code, the client gets its own depth surface back,
    // and everything made on the device is released. The image stays loaded: the client keeps pointers to the CVar
    // names and values given to it (cvars.cpp).
    volatile LONG g_hotState  = 0;         // 1: a detach is asked for; 2: done
    HANDLE        g_hotDone   = nullptr;   // set when the detach is done
    volatile LONG g_attaching = 0;         // the attach thread is still patching

    int RestoreSlots()
    {
        int held = 0;
        const auto hot = HotCall<HotUnhookFn>("ComfyHotUnhook");
        for (auto it = g_patched.rbegin(); it != g_patched.rend(); ++it)
        {
            if (hot)
            {
                held += hot(it->hook) ? 0 : 1;
                continue;
            }
            DWORD prot = 0;
            if (!VirtualProtect(it->slot, sizeof(void*), PAGE_READWRITE, &prot))
            {
                ++held;
                continue;
            }
            if (InterlockedCompareExchangePointer(it->slot, *it->orig, it->hook) != it->hook)
                ++held;   // another hook sits on ours: it stays, and calls into this image, which stays loaded
            VirtualProtect(it->slot, sizeof(void*), prot, &prot);
        }
        const int n = static_cast<int>(g_patched.size());
        g_patched.clear();
        return n - held;
    }

    // The next copy keeps what /atmos set and the hour shown: a test's settings stay through a reload.
    void HotHandOver()
    {
        const auto put = HotCall<HotPutFn>("ComfyHotPut");
        if (!put)
            return;
        std::string over;
        for (const auto& kv : ConfigOverrides())
            over += kv.first + "=" + kv.second + "\n";
        put("comfyatmos.overrides", over.c_str());
        put("comfyatmos.time", TimeHandOver().c_str());
    }

    std::string HotTake(const char* key)
    {
        const auto get = HotCall<HotGetFn>("ComfyHotGet");
        const DWORD need = get ? get(key, nullptr, 0) : 0;
        if (!need)
            return std::string();
        std::string v(need, ' ');
        get(key, &v[0], need);
        v.resize(need - 1);
        return v;
    }

    void HotDetach(IDirect3DDevice9* dev)
    {
        MemTraceReport("at detach, before the clean-up");
        HotHandOver();
        const size_t slots = g_patched.size();
        const int restored = RestoreSlots();
        GrassDetach();
        WeatherDetach();
        DepthDetach(dev);   // after the slots: its SetDepthStencilSurface goes straight to the device
        ShadowReset();
        VolumeReset();
        RaysReset();
        CoverReset();
        BenchReset();
        LampsReset();
        LampGlowReset();
        SpellAboveReset();
        SunShadowsReset();
        BodyMaskReset();
        TerrainShadeReset();
        SpellsDrop();
        GameGlowReset();
        WaterReset();
        GradeReset();
        SunDotReset();
        BeaconReset();
        GrassReset();
        MapTerrainDetach();
        VolumeDetach();
        ShaderCacheDetach();
        MemTraceReport("after the clean-up");
        Log("hot reload: detached, %d of %u slots given back; this copy does nothing from now on", restored,
            static_cast<unsigned>(slots));
    }

    HRESULT STDMETHODCALLTYPE hkPresent(IDirect3DDevice9* dev, const RECT* src, const RECT* dst,
                                        HWND wnd, const RGNDATA* dirty)
    {
        if (g_hotState == 1)
        {
            const PresentFn present = g_oPresent;
            HotDetach(dev);
            InterlockedExchange(&g_hotState, 2);
            SetEvent(g_hotDone);
            return present(dev, src, dst, wnd, dirty);
        }
        TimeScanTick();
        TimeApply("Present");
        CheckDevice(dev);
        FlushSpells(dev, kSpellsOther);   // a frame whose world never ended
        StartupFrame(g_raysDone || g_raysArmed || g_worldEnded);   // the start-up measurement (2026-10-06)
        // Between captures, so the pass's own draws and state changes never show up in a probe.
        // Armed but never fired: nothing was drawn to the back buffer after the world (UI hidden, say),
        // so the finished frame is exactly the world and the pass can run here.
        ++g_placeFrames;
        if (g_raysDone)
            ++g_placeUi;
        else if (g_raysArmed)
            ++g_placePresent;
        else if (g_worldEnded)
            ++g_placeUnarmed;
        else
            ++g_placeNoWorld;
        if (g_raysArmed)
            FireRays(dev, "at Present (no UI draw followed)");
        g_inPass = true;
        if (g_cfg.rays.placement == 1)             // over the finished frame, UI included
        {
            BenchSectionBegin(dev, kBenchRays);
            const bool drawn = RaysPresent(dev);
            BenchSectionEnd(dev, kBenchRays, drawn);
        }
        else
        {
            RaysPresent(dev);                      // ends the frame for the rays
        }
        g_inPass = false;
        g_raysArmed = false;
        g_raysDone  = false;
        g_volumePending = false;     // the rays never armed: no place before the UI was found this frame

        if (g_probe.active)
        {
            Log("  after our passes: %u draws, %u of them unblended or pixel-shaded (listed as LATE)",
                g_probe.lateDraws, g_probe.lateListed);
            Log("--- end frame %llu: %u draws, %u fogged (%u of those through a vertex shader), "
                "%u fog state sets, %u vs constant uploads ---",
                g_frame, g_probe.draws, g_probe.fogged, g_probe.foggedVs, g_probe.fogSets, g_probe.constSets);
            // The groups, most draws first.
            std::vector<std::pair<std::string, DrawGroup>> groups(g_probeGroups.begin(), g_probeGroups.end());
            std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
            Log("--- the frame's draws in %u groups (by call, texture, blend, depth write, vertex format) ---",
                static_cast<unsigned>(groups.size()));
            for (size_t i = 0; i < groups.size() && i < 80; ++i)
                Log("  group %4u draws, %6u prims, %7u verts, tex %ux%u: %s", groups[i].second.count,
                    groups[i].second.prims, groups[i].second.verts, groups[i].second.w, groups[i].second.h,
                    groups[i].first.c_str());
            g_probeGroups.clear();
            g_probe = Probe();
        }

        // What the whole thing costs, measured on ordinary frames: the probe's own readbacks make its
        // numbers meaningless, and a mod that hitches is worse than one that does nothing.
        {
            static double last = 0.0, worstFrame = 0.0, sumFrame = 0.0, sumShadow = 0.0, worstShadow = 0.0;
            static unsigned frames = 0, sumDrawn = 0, sumSkipped = 0;
            const double now = Now();
            BenchFrame(dev, last > 0.0 ? now - last : 0.0);
            FrameLogFrame(last > 0.0 ? now - last : 0.0);
            if (last > 0.0)
            {
                const double dt = now - last;
                sumFrame += dt;
                if (dt > worstFrame) worstFrame = dt;
                unsigned drawn = 0, skipped = 0;
                const double sh = ShadowReplaySeconds(drawn, skipped);
                sumShadow += sh;
                if (sh > worstShadow) worstShadow = sh;
                sumDrawn += drawn;
                sumSkipped += skipped;
                // Only with [general] trace = 1: every write opens and closes comfyatmos.log, and in normal
                // play the benchmark (Alt+F12) gives the same numbers when they are wanted.
                if (++frames >= 300 && g_cfg.trace)
                {
                    unsigned copyFailed = 0;
                    const unsigned copies = ShadowCopies(copyFailed);
                    Log("cost: %.1f fps (%.2f ms/frame, worst %.2f), shadow replay %.2f ms (worst %.2f), "
                        "%u casters drawn, %u outside the map, %u shader registers each, %u copied chunks (%u failed)",
                        frames / sumFrame, 1000.0 * sumFrame / frames, 1000.0 * worstFrame,
                        1000.0 * sumShadow / frames, 1000.0 * worstShadow, sumDrawn / frames,
                        sumSkipped / frames, g_maxConstReg, copies, copyFailed);
                }
                if (frames >= 300)
                {
                    frames = 0; sumFrame = sumShadow = worstFrame = worstShadow = 0.0;
                    sumDrawn = sumSkipped = 0;
                }
            }
            last = now;
        }
        ShadowFrameEnd();
        ClientFrameEnd();
        VolumeFrameEnd();
        LampsFrameEnd();
        BodyMarkFrameEnd(dev);
        WaterFrameEnd(dev);
        GrassFrameEnd();
        LightsFrame();
        WeatherFrameEnd();
        MistFileReady();   // the rain mist's texture asked of the loader until it is read
        SplashFileReady(); // and the rain splash's
        SpellAboveFrameBegin();
        SpellLightFrameBegin();
        SpellsFrameEnd();
        // Swimming: the water fills the screen and its cost is the frame's (water.cpp). A frame log of 12 s, once
        // a minute while the player is in the water: the log then gives the swimming frames' times, our CPU and
        // the water's GPU time without anyone typing a command.
        {
            static double nextSwim = 0.0;
            const double now = Now();
            if (now >= nextSwim && !FrameLogRunning() && !BenchRunning() && WaterPlayerIn())
            {
                nextSwim = now + 60.0;
                float pl[3] = {};
                if (ClientPlayer(pl))
                    Log("framelog: swimming at (%.1f %.1f %.1f): 12 s of frames timed", pl[0], pl[1], pl[2]);
                FrameLogStart(12.0);
            }
        }
        g_frameDraws = 0;
        g_lastPersp  = false;
        g_worldEnded = false;
        g_earlyDone  = false;
        g_fogTallyN  = 0;   // a frame with no world end counts again from nothing
        g_skyPhase  = true;
        g_skySunSeen = false;
        g_cloudsDone = false;
        SunFrameStart();

        PollKeys(dev);
        // The on-screen stats (/atmos stats), once a second: the frame rate, the shadow cache, the fog.
        {
            static double statsLast = 0.0;
            static unsigned statsFrames = 0;
            ++statsFrames;
            const double now = Now();
            if (statsLast == 0.0)
                statsLast = now;
            if (now - statsLast >= 1.0)
            {
                // As name=value; pairs, which the addon lays out (ComfyAtmosphere.lua, StatsBuild).
                char line[200];
                float pl[3] = {};
                char map[64] = "";
                const bool havePl = ClientPlayer(pl);
                ClientMapName(map, sizeof(map));
                // gz: the ground under the player from the map files, or a building's floor below it if higher
                // (2026-10-03), for wow-test-tool's wait for the ground. Empty until the tile is read.
                float gz = 0.0f, fz = 0.0f;
                bool haveGz = havePl && MapGroundHeight(pl[0], pl[1], gz);
                if (havePl && MapFloorHeight(pl[0], pl[1], pl[2] + 2.0f, fz) && (!haveGz || fz > gz))
                {
                    gz = fz;
                    haveGz = true;
                }
                char gzText[24] = "";
                if (haveGz)
                    snprintf(gzText, sizeof(gzText), "%.1f", gz);
                snprintf(line, sizeof(line), "fps=%.0f;x=%.1f;y=%.1f;z=%.1f;gz=%s;pos=%d;map=%s;",
                         statsFrames / (now - statsLast), pl[0], pl[1], pl[2], gzText, havePl ? 1 : 0, map);
                std::string text = line;
                // Inside a building (2026-10-07): MapIndoors's answer and the step that decided it.
                char why[160] = "";
                const bool in = havePl && MapIndoors(pl, why, sizeof(why));
                for (char* c = why; *c; ++c)
                    if (*c == ';' || *c == '=')
                        *c = ' ';
                snprintf(line, sizeof(line), "in=%d;inwhy=%s;", in ? 1 : 0, havePl ? why : "no player");
                text += line;
                SunStatsText(text);
                ShadowStatsText(text);
                VolumeStatsText(text);
                CVarsStats(text);
                statsLast = now;
                statsFrames = 0;
            }
        }
        if (CVarsPoll())
            BenchCancel("a control in Video > Atmosphere moved", false);
        CVarsTime();
        ProbeClipTick();

        g_frame++;
        if (g_probe.armed)
        {
            g_probe = Probe();
            g_probe.active = true;
            LogFog("probe");
            Log("passes: %u frames since the last probe: before the UI in %u, at Present in %u, world ended but "
                "never armed in %u, no world end found in %u", g_placeFrames, g_placeUi, g_placePresent,
                g_placeUnarmed, g_placeNoWorld);
            g_placeFrames = g_placeUi = g_placePresent = g_placeUnarmed = g_placeNoWorld = 0;
            float hour = 0.0f;
            if (ClientHour(hour))
                Log("night: game time %02d:%02d, night %.2f, rays and light x %.2f ([night] strength %.0f)",
                    static_cast<int>(hour), static_cast<int>(hour * 60.0f) % 60, NightWeight(hour), NightScale(),
                    g_cfg.night.strength);
            else
                Log("night: no game clock at [client] clockAddr, so the rays and the light keep their day strength");
            SunProbe();
            Log("depth: last frame, %u see-through model draws and %u depth-only model passes of stealthed units, %u "
                "of them drawn into the scratch depth (in order: %s; D depth, C colour, L a layer, + a copy of the world's depth), the rest without "
                "depth ([depth] seeThrough %d); the camera %.1f yd from you%s; %s",
                g_seeThroughLast, g_depthOnlyLast, g_scratchLast, g_stealthOrderLast[0] ? g_stealthOrderLast : "none",
                g_cfg.depth.seeThrough ? 1 : 0, g_ownDist,
                g_ownMounted ? " (mounted)" : "",
                g_ownFaded ? "near: without the scratch it would be off" : "not near");
            DepthProbe();
            ShadowProbe();
            VolumeProbe();
            CloudsProbe();
            CoverProbe();
            LampsProbe(dev);
            LampGlowProbe();
            SunShadowsProbe();
            BodyMaskProbe();
            WaterProbe();
            BeaconProbe();
            GrassProbe();
            LightsProbe();
            WeatherProbe();
            TimeProbe();
            IDirect3DSurface9* bb = nullptr;
            if (SUCCEEDED(dev->lpVtbl->GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb)
            {
                Log("--- back buffer is %p ---", bb);
                bb->lpVtbl->Release(bb);
            }
            Log("--- begin frame %llu capture ---", g_frame);
        }
        return g_oPresent(dev, src, dst, wnd, dirty);
    }

    // Reset puts every render state back to its default, and the client sets what it needs again
    // afterwards, so the mirror goes back to defaults too, rather than re-pushing stale values.
    HRESULT STDMETHODCALLTYPE hkReset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp)
    {
        CheckDevice(dev);
        g_worldRt = nullptr;   // the client makes its targets again
        DepthReset(dev);   // Reset fails outright while any D3DPOOL_DEFAULT object is alive
        ShadowReset();
        VolumeReset();
        RaysReset();
        CoverReset();
        BenchReset();
        LampsReset();
        LampGlowReset();
        SpellAboveReset();
        SunShadowsReset();
        BodyMaskReset();
        TerrainShadeReset();
        SpellsDrop();
        GameGlowReset();
        WaterReset();
        GradeReset();
        SunDotReset();
        CloudsReset();
        ForgetMistTextures();
        BeaconReset();
        GrassReset();
        const HRESULT hr = g_oReset(dev, pp);
        if (SUCCEEDED(hr))
        {
            g_fog      = ClientFog();
            g_haveWorldFog = false;
            g_haveWorldFogColor = false;
            g_haveLastFogColor = false;
            g_fogTallyN = 0;
            g_fogEnable = 0;
            g_vshader  = nullptr;
            Log("device reset: fog mirror cleared");
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE hkSetRenderState(IDirect3DDevice9* dev, D3DRENDERSTATETYPE st, DWORD value)
    {
        SpellAboveShadowRS(st, value);
        switch (st)
        {
        case D3DRS_FOGSTART:
            g_fog.start = value; g_fog.haveStart = true;
            break;

        case D3DRS_FOGEND:
            g_fog.end = value; g_fog.haveEnd = true;
            if (!g_worldEnded && D2F(value) > 2.0f)
            {
                g_worldFogEnd   = value;
                g_worldFogStart = g_fog.start;
                g_haveWorldFog  = true;
            }
            break;

        case D3DRS_FOGDENSITY:
            g_fog.density = value; g_fog.haveDensity = true;
            break;

        case D3DRS_FOGCOLOR:
            g_fog.color = value; g_fog.haveColor = true;
            if (!g_worldEnded && (value & 0xFFFFFF) != 0)
            {
                g_lastFogColor = value;
                g_haveLastFogColor = true;
            }
            break;

        case D3DRS_FOGENABLE:
            g_fogEnable = value;
            break;

        case D3DRS_ZENABLE:
            if (g_probe.active)
                Log("  [draw %4u] ZENABLE        %u", g_probe.draws, value);
            break;

        default:
            break;
        }
        NoteFogState(st, value, value);
        return g_oSetRS(dev, st, value);
    }

    // Game Glow ([colour] gameGlow): the Full Screen Glow's composite, scaled (gameglow.cpp). Only under a 2D
    // projection (2026-10-16, the owner: squares round Stormwind's lamps with Game Glow under 100). The client binds
    // the same shader in the world for a lamp's flame sprite, with v0.z at 1 to take its second texture alone; the
    // copy scaled v0.z down and mixed in the first texture, a DXT3 whose colour is yellow under its clear part, and
    // the sprite's whole quad was added. The client may leave a shader bound across the switch without setting it
    // again, so the switch itself puts the right one in place (hkSetTransform).
    IDirect3DPixelShader9* g_psClient = nullptr;   // the client's last pixel shader, before any swap; compared only
    float GameGlowScale()
    {
        return g_cfg.master ? g_cfg.colour.gameGlow * 0.01f : 1.0f;
    }
    void GameGlowOnSwitch(IDirect3DDevice9* dev, bool persp)
    {
        IDirect3DPixelShader9* cur = nullptr;
        if (FAILED(dev->lpVtbl->GetPixelShader(dev, &cur)) || !cur)
            return;
        if (persp && GameGlowIsCopy(cur) && g_psClient)
        {
            g_oSetPS(dev, g_psClient);
            SpellAboveShadowPS(g_psClient);
        }
        else if (!persp && cur == g_psClient)
        {
            IDirect3DPixelShader9* swapped = GameGlowSwap(dev, cur, GameGlowScale());
            if (swapped != cur)
            {
                g_oSetPS(dev, swapped);
                SpellAboveShadowPS(swapped);
            }
        }
        cur->lpVtbl->Release(cur);
    }

    // Where the world ends and the UI begins. A probe of this client shows the world drawn under a
    // perspective projection, then (in the same call sequence that parks fog at start 0 / end 1 /
    // magenta) the first switch to an orthographic one, after which it is all UI. With Full Screen Glow
    // off, that first perspective -> non-perspective switch, with some world already drawn, is where the
    // world ends; with it on, hkSetRenderTarget sees the end first. The draw minimum skips a flip the
    // client makes at the top of the frame, before anything is drawn.
    HRESULT STDMETHODCALLTYPE hkSetTransform(IDirect3DDevice9* dev, D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m)
    {
        CheckDevice(dev);
        SpellAboveShadowTransform(st, m);
        if (g_inPass)
            return g_oSetTransform(dev, st, m);   // our passes' own transforms: not the client's camera
        SunSetTransform(st, m);
        if (st == D3DTS_WORLD && m)
            g_world = *m;
        if (st == D3DTS_VIEW && m)
            g_viewAll = *m;
        if (st == D3DTS_PROJECTION && m)
            g_projAll = *m;
        if (st == D3DTS_PROJECTION && m)
        {
            const bool persp = fabsf(m->m[2][3] - 1.0f) < 1e-3f && fabsf(m->m[3][3]) < 1e-3f;
            if (g_probe.active && persp != g_lastPersp)
                Log("  [draw %4u] PROJECTION     %s (m33=%.3f)", g_probe.draws,
                    persp ? "perspective" : "NOT perspective", m->m[3][3]);

            if (!persp && g_lastPersp && WorldBegun())
            {
                WorldEnded(dev, "switch to 2D");   // glow off: the world ends here instead
                // The rays wait for the first UI draw (see FireRays).
                if (!g_raysArmed && !g_raysDone)
                {
                    IDirect3DSurface9* bb = nullptr;
                    if (SUCCEEDED(dev->lpVtbl->GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb)
                    {
                        g_bbArmed   = bb;
                        g_raysArmed = true;
                        bb->lpVtbl->Release(bb);
                        if (g_probe.active)
                            Log("  [draw %4u] RAYS ARMED     world -> UI switch", g_probe.draws);
                    }
                }
            }
            if (persp != g_lastPersp)
                GameGlowOnSwitch(dev, persp);
            g_lastPersp = persp;
        }
        return g_oSetTransform(dev, st, m);
    }

    // The terrain's shader, swapped for a copy with less of its baked shadow while the sun shadows draw
    // (terrainshade.cpp). What is kept follows the sun shadows' share, so it is back in full at dusk.
    HRESULT STDMETHODCALLTYPE hkSetPixelShader(IDirect3DDevice9* dev, IDirect3DPixelShader9* sh)
    {
        if (!g_inPass && sh)
        {
            g_psClient = sh;
            const float share = g_cfg.master ? SunShadowsShare() : 0.0f;
            const float keep  = 1.0f - (1.0f - g_cfg.sunShadows.baked) * share;
            sh = TerrainShadeSwap(dev, sh, keep);
            if (!g_lastPersp)
                sh = GameGlowSwap(dev, sh, GameGlowScale());
        }
        SpellAboveShadowPS(sh);
        return g_oSetPS(dev, sh);
    }

    HRESULT STDMETHODCALLTYPE hkSetVertexShader(IDirect3DDevice9* dev, IDirect3DVertexShader9* sh)
    {
        g_vshader = sh;
        DumpShader(sh);
        SpellAboveShadowVS(sh);
        return g_oSetVS(dev, sh);
    }

    // Around the world -> UI boundary the probe logs every draw in detail: which render target it lands
    // on, what it samples, and how it blends. That is what shows what the client's glow does after the
    // world ends.
    // Two windows get the detail: the first draws of the frame, where the sky (and the sun disc in it)
    // is drawn, and the draws around the world -> UI boundary. For the sky window each line also carries
    // where the draw sits relative to the camera: this client renders camera-relative, so a sky object's
    // world translation (or, for a draw with an identity world, its first vertex) is a direction out from
    // the camera, logged as azimuth/elevation, the same frame the sun direction is logged in.
    void SkyPosition(IDirect3DDevice9* dev, bool indexed, UINT first, UINT nv, const void* upData, char* out, size_t cap)
    {
        float p[3] = { g_world.m[3][0], g_world.m[3][1], g_world.m[3][2] };
        const char* src = "world";
        if (p[0] * p[0] + p[1] * p[1] + p[2] * p[2] < 1e-6f && nv && nv <= 64)
        {
            // Identity world: the position is in the vertices. Position is at offset 0 in every layout
            // this client uses (see comfygrass's probe); read one vertex, probe frames only.
            float v[3] = {};
            bool ok = false;
            if (upData)
            {
                memcpy(v, upData, sizeof(v));
                ok = true;
            }
            else
            {
                IDirect3DVertexBuffer9* vb = nullptr;
                UINT off = 0, stride = 0;
                if (SUCCEEDED(dev->lpVtbl->GetStreamSource(dev, 0, &vb, &off, &stride)) && vb && stride >= 12)
                {
                    void* ptr = nullptr;
                    if (SUCCEEDED(vb->lpVtbl->Lock(vb, off + first * stride, 12, &ptr, D3DLOCK_READONLY)) && ptr)
                    {
                        memcpy(v, ptr, sizeof(v));
                        vb->lpVtbl->Unlock(vb);
                        ok = true;
                    }
                }
                if (vb) vb->lpVtbl->Release(vb);
            }
            (void)indexed;
            if (ok)
            {
                p[0] = v[0]; p[1] = v[1]; p[2] = v[2];
                src = "vert0";
            }
        }
        const float len = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        if (len < 1e-3f)
        {
            _snprintf_s(out, cap, _TRUNCATE, " at origin");
            return;
        }
        const float az = atan2f(p[1], p[0]) * 57.29578f;
        const float el = asinf(p[2] / len) * 57.29578f;
        _snprintf_s(out, cap, _TRUNCATE, " %s=(%.1f %.1f %.1f) dist=%.1f az=%.1f el=%.1f",
                    src, p[0], p[1], p[2], len, az, el);
    }

    // Row vector times matrix, D3D9's convention.
    void Mul4(const float in[4], const D3DMATRIX& m, float out[4])
    {
        for (int c = 0; c < 4; ++c)
            out[c] = in[0] * m.m[0][c] + in[1] * m.m[1][c] + in[2] * m.m[2][c] + in[3] * m.m[3][c];
    }

    // For the handful of tiny draws at the top of the frame (the sky's sprites): every vertex, the
    // matrices, and where the draw's centre lands on screen through the client's own transforms. The
    // sun disc is whichever of these lands where the sun is seen.
    void DumpSkyDraw(IDirect3DDevice9* dev, UINT first, UINT nv, const void* upData)
    {
        float verts[8][3] = {};
        UINT  stride = 0;
        bool  ok = false;
        if (upData)
        {
            // UP draws carry their own stride; not known here, so only the first vertex is trusted.
            memcpy(verts[0], upData, 12);
            nv = 1;
            ok = true;
        }
        else
        {
            IDirect3DVertexBuffer9* vb = nullptr;
            UINT off = 0;
            if (SUCCEEDED(dev->lpVtbl->GetStreamSource(dev, 0, &vb, &off, &stride)) && vb && stride >= 12)
            {
                void* ptr = nullptr;
                if (SUCCEEDED(vb->lpVtbl->Lock(vb, off + first * stride, nv * stride, &ptr, D3DLOCK_READONLY)) && ptr)
                {
                    for (UINT i = 0; i < nv; ++i)
                        memcpy(verts[i], static_cast<const uint8_t*>(ptr) + i * stride, 12);
                    vb->lpVtbl->Unlock(vb);
                    ok = true;
                }
            }
            if (vb) vb->lpVtbl->Release(vb);
        }
        if (!ok)
        {
            Log("        (vertices unreadable)");
            return;
        }

        float c[4] = { 0, 0, 0, 1 };
        for (UINT i = 0; i < nv; ++i)
        {
            Log("        v%u = (%9.3f %9.3f %9.3f)  stride=%u", i, verts[i][0], verts[i][1], verts[i][2], stride);
            c[0] += verts[i][0] / nv; c[1] += verts[i][1] / nv; c[2] += verts[i][2] / nv;
        }
        const D3DMATRIX* mats[3]  = { &g_world, &g_viewAll, &g_projAll };
        const char*      names[3] = { "world", "view", "proj" };
        for (int mi = 0; mi < 3; ++mi)
            for (int r = 0; r < 4; ++r)
                Log("        %s[%d] = %9.4f %9.4f %9.4f %9.4f", names[mi], r,
                    mats[mi]->m[r][0], mats[mi]->m[r][1], mats[mi]->m[r][2], mats[mi]->m[r][3]);

        float w[4], v[4], p[4];
        Mul4(c, g_world, w);
        Mul4(w, g_viewAll, v);
        Mul4(v, g_projAll, p);
        const float wl = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
        if (p[3] > 1e-5f)
            Log("        centre: world (%.3f %.3f %.3f) az=%.1f el=%.1f -> view (%.3f %.3f %.3f) -> screen uv (%.3f, %.3f)",
                w[0], w[1], w[2], wl > 1e-5f ? atan2f(w[1], w[0]) * 57.29578f : 0.0f,
                wl > 1e-5f ? asinf(w[2] / wl) * 57.29578f : 0.0f, v[0], v[1], v[2],
                p[0] / p[3] * 0.5f + 0.5f, -p[1] / p[3] * 0.5f + 0.5f);
        else
            Log("        centre: world (%.3f %.3f %.3f), behind the camera (w=%.4f)", w[0], w[1], w[2], p[3]);
    }

    void GroupDraw(IDirect3DDevice9* dev, const char* kind, UINT pc, UINT nv)
    {
        auto* d = dev->lpVtbl;
        IDirect3DBaseTexture9* tex = nullptr;
        IDirect3DPixelShader9* ps = nullptr;
        DWORD blend = 0, src = 0, dst = 0, zw = 0, fvf = 0;
        d->GetTexture(dev, 0, &tex);
        d->GetPixelShader(dev, &ps);
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zw);
        d->GetFVF(dev, &fvf);
        char key[160];
        snprintf(key, sizeof(key), "%-15s tex0=%p ps=%p vs=%p blend=%lu src=%lu dst=%lu zw=%lu fvf=0x%lX", kind, tex, ps,
                 g_vshader, blend, src, dst, zw, fvf);
        DrawGroup& g = g_probeGroups[key];
        if (g.count == 0 && tex && tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE)
        {
            D3DSURFACE_DESC td = {};
            auto* t2 = reinterpret_cast<IDirect3DTexture9*>(tex);
            if (SUCCEEDED(t2->lpVtbl->GetLevelDesc(t2, 0, &td)))
                g.w = td.Width, g.h = td.Height;
        }
        ++g.count;
        g.prims += pc;
        g.verts += nv;
        if (tex) tex->lpVtbl->Release(tex);
        if (ps) ps->lpVtbl->Release(ps);
    }

    // The sky's colours (2026-10-07), to line the water and the fog up with the zone's sky. The dome is the sky
    // phase's untextured draw (draw 1 by day): format 0x42, a position and a colour for each vertex, drawn additive
    // (122 vertices in the probe of 2026-10-03). Its colours are logged by height: one line for each ring of
    // vertices, highest first, with the colours' range where a ring is not one colour.
    void SkyColours(IDirect3DDevice9* dev, UINT first, UINT nv)
    {
        DWORD fvf = 0;
        dev->lpVtbl->GetFVF(dev, &fvf);
        if (fvf != (D3DFVF_XYZ | D3DFVF_DIFFUSE) || nv < 8 || nv > 2048)
            return;
        IDirect3DVertexBuffer9* vb = nullptr;
        UINT off = 0, stride = 0;
        if (FAILED(dev->lpVtbl->GetStreamSource(dev, 0, &vb, &off, &stride)) || !vb || stride < 16)
        {
            if (vb) vb->lpVtbl->Release(vb);
            return;
        }
        struct Ring { unsigned n = 0; DWORD lo = 0xFFFFFFFF, hi = 0; DWORD first = 0; };
        std::map<int, Ring, std::greater<int>> rings;   // by elevation, in tenths of a degree
        void* ptr = nullptr;
        if (SUCCEEDED(vb->lpVtbl->Lock(vb, off + first * stride, nv * stride, &ptr, D3DLOCK_READONLY)) && ptr)
        {
            for (UINT i = 0; i < nv; ++i)
            {
                const uint8_t* v = static_cast<const uint8_t*>(ptr) + i * stride;
                float p[3];
                DWORD col = 0;
                memcpy(p, v, sizeof(p));
                memcpy(&col, v + 12, sizeof(col));
                const float len = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
                if (len < 1e-4f)
                    continue;
                Ring& r = rings[static_cast<int>(lroundf(asinf(p[2] / len) * 572.9578f))];
                if (r.n++ == 0)
                    r.first = col;
                // The range by brightness, so lo and hi are two real colours of the ring.
                const auto lum = [](DWORD c) { return ((c >> 16) & 0xFF) + ((c >> 8) & 0xFF) + (c & 0xFF); };
                if (r.n == 1 || lum(col) < lum(r.lo)) r.lo = col;
                if (r.n == 1 || lum(col) > lum(r.hi)) r.hi = col;
            }
            vb->lpVtbl->Unlock(vb);
        }
        vb->lpVtbl->Release(vb);
        Log("        sky colours (0xAARRGGBB), %u vertices in %zu rings by elevation:", nv, rings.size());
        for (const auto& [el, r] : rings)
            if (r.lo == r.hi)
                Log("        el %6.1f: %3u x %08lX", el / 10.0f, r.n, r.first);
            else
                Log("        el %6.1f: %3u x %08lX to %08lX", el / 10.0f, r.n, r.lo, r.hi);
    }

    void DetailDraw(IDirect3DDevice9* dev, const char* kind, D3DPRIMITIVETYPE prim, UINT pc,
                    bool indexed, UINT first, UINT nv, const void* upData)
    {
        if (g_inPass)
            return;
        GroupDraw(dev, kind, pc, nv);
        // The game's own lighthouse light, to find it: through a vertex shader by its bones, else by the world matrix.
        {
            const float ff[3] = { g_world.m[3][0], g_world.m[3][1], g_world.m[3][2] };
            BeaconProbeDraw(dev, kind, pc, nv, g_vshader ? nullptr : ff);
        }
        const bool early    = g_probe.draws < 300;
        const bool boundary = g_probe.boundary != 0xFFFFFFFF && g_probe.draws <= g_probe.boundary + 40;
        if (!early && !boundary)
        {
            // Probe (2026-12-26): every draw that lays a blended surface over what is behind it without writing
            // depth and without adding (water, glass, smoke), and every 0x152 draw: where the client's water is
            // drawn and what it is made of. One frame per probe.
            {
                DWORD pb = 0, pz = 1, psrc = 0, pdst = 0, pfvf = 0;
                dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &pb);
                dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &pz);
                dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &psrc);
                dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &pdst);
                dev->lpVtbl->GetFVF(dev, &pfvf);
                if (pfvf == 0x152 || (pb && !pz && pdst != D3DBLEND_ONE))
                {
                    IDirect3DBaseTexture9* ptex = nullptr;
                    IDirect3DPixelShader9* pps = nullptr;
                    dev->lpVtbl->GetTexture(dev, 0, &ptex);
                    dev->lpVtbl->GetPixelShader(dev, &pps);
                    UINT tw = 0, th = 0;
                    if (ptex && ptex->lpVtbl->GetType(ptex) == D3DRTYPE_TEXTURE)
                    {
                        D3DSURFACE_DESC td = {};
                        auto* t2 = reinterpret_cast<IDirect3DTexture9*>(ptex);
                        if (SUCCEEDED(t2->lpVtbl->GetLevelDesc(t2, 0, &td)))
                            tw = td.Width, th = td.Height;
                    }
                    Log("  [draw %4u] OVER %-15s prims=%u verts=%u tex0=%p %ux%u ps=%p vs=%p blend=%u src=%u dst=%u zw=%u fvf=0x%X",
                        g_probe.draws, kind, pc, nv, ptex, tw, th, pps, g_vshader, pb, psrc, pdst, pz, pfvf);
                    if (ptex) ptex->lpVtbl->Release(ptex);
                    if (pps) pps->lpVtbl->Release(pps);
                }
            }
            if (!g_probe.afterPass)
                return;
            ++g_probe.lateDraws;
            IDirect3DSurface9*     lrt = nullptr;
            IDirect3DPixelShader9* lps = nullptr;
            IDirect3DBaseTexture9* ltex = nullptr;
            DWORD lblend = 0, lcw = 0;
            dev->lpVtbl->GetRenderTarget(dev, 0, &lrt);
            dev->lpVtbl->GetPixelShader(dev, &lps);
            dev->lpVtbl->GetTexture(dev, 0, &ltex);
            dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &lblend);
            dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE, &lcw);
            if ((!lblend || lps) && lcw && g_probe.lateListed < 60)
            {
                ++g_probe.lateListed;
                UINT w = 0, h = 0;
                if (ltex && ltex->lpVtbl->GetType(ltex) == D3DRTYPE_TEXTURE)
                {
                    D3DSURFACE_DESC td = {};
                    auto* t2 = reinterpret_cast<IDirect3DTexture9*>(ltex);
                    if (SUCCEEDED(t2->lpVtbl->GetLevelDesc(t2, 0, &td)))
                        w = td.Width, h = td.Height;
                }
                DWORD fvf = 0;
                dev->lpVtbl->GetFVF(dev, &fvf);
                Log("  [draw %4u] LATE %-15s prims=%u verts=%u tex0=%p %ux%u ps=%p vs=%p blend=%u cw=0x%X fvf=0x%X rt=%p",
                    g_probe.draws, kind, pc, nv, ltex, w, h, lps, g_vshader, lblend, lcw, fvf, lrt);
            }
            if (lrt) lrt->lpVtbl->Release(lrt);
            if (lps) lps->lpVtbl->Release(lps);
            if (ltex) ltex->lpVtbl->Release(ltex);
            return;
        }
        IDirect3DSurface9*     rt  = nullptr;
        IDirect3DBaseTexture9* tex = nullptr;
        IDirect3DPixelShader9* ps  = nullptr;
        DWORD blend = 0, src = 0, dst = 0, zen = 0;
        auto* d = dev->lpVtbl;
        d->GetRenderTarget(dev, 0, &rt);
        d->GetTexture(dev, 0, &tex);
        d->GetPixelShader(dev, &ps);
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        d->GetRenderState(dev, D3DRS_ZENABLE, &zen);
        DWORD zwrite = 0;
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        char where[128] = "";
        if (early)
            SkyPosition(dev, indexed, first, nv, upData, where, sizeof(where));
        Log("  [draw %4u] %-15s prim=%d prims=%u verts=%u tex0=%p ps=%p vs=%p blend=%u src=%u dst=%u z=%u zw=%u rt=%p%s",
            g_probe.draws, kind, static_cast<int>(prim), pc, nv, tex, ps, g_vshader, blend, src, dst, zen, zwrite,
            rt, where);
        if (early && g_probe.draws < 32 && nv && nv <= 8)
            DumpSkyDraw(dev, first, nv, upData);
        if (early && g_skyPhase && !tex && !upData && nv > 8)
            SkyColours(dev, first, nv);
        // Each texture stage: size, format, and how it combines. For finding the terrain's baked shadow,
        // which is a small texture of its own (2026-09-29).
        {
            char stages[512] = "";
            size_t at = 0;
            DWORD fvf = 0;
            d->GetFVF(dev, &fvf);
            for (DWORD st = 0; st < 4; ++st)
            {
                IDirect3DBaseTexture9* t = nullptr;
                d->GetTexture(dev, st, &t);
                DWORD cop = 0, aop = 0, carg1 = 0, carg2 = 0;
                d->GetTextureStageState(dev, st, D3DTSS_COLOROP, &cop);
                d->GetTextureStageState(dev, st, D3DTSS_ALPHAOP, &aop);
                d->GetTextureStageState(dev, st, D3DTSS_COLORARG1, &carg1);
                d->GetTextureStageState(dev, st, D3DTSS_COLORARG2, &carg2);
                unsigned w = 0, h = 0, fmt = 0;
                if (t && t->lpVtbl->GetType(t) == D3DRTYPE_TEXTURE)
                {
                    D3DSURFACE_DESC td = {};
                    auto* t2 = reinterpret_cast<IDirect3DTexture9*>(t);
                    if (SUCCEEDED(t2->lpVtbl->GetLevelDesc(t2, 0, &td)))
                    {
                        w = td.Width; h = td.Height; fmt = static_cast<unsigned>(td.Format);
                    }
                }
                const int n = snprintf(stages + at, sizeof(stages) - at, " s%lu=%p %ux%u f%u cop%lu(%lu,%lu) aop%lu",
                                       st, t, w, h, fmt, cop, carg1, carg2, aop);
                if (n > 0 && at + n < sizeof(stages))
                    at += n;
                if (t) t->lpVtbl->Release(t);
            }
            Log("        fvf=0x%lX%s", fvf, stages);
        }
        // The pixel shader's bytecode, once each, next to the log: comfyatmos_ps_<address>.bin.
        if (ps)
        {
            static void* dumped[32] = {};
            bool seen = false;
            int  free = -1;
            for (int i = 0; i < 32; ++i)
            {
                seen = seen || dumped[i] == ps;
                if (!dumped[i] && free < 0)
                    free = i;
            }
            UINT size = 0;
            if (!seen && free >= 0 && SUCCEEDED(ps->lpVtbl->GetFunction(ps, nullptr, &size)) && size > 0 &&
                size < 65536)
            {
                dumped[free] = ps;
                std::vector<unsigned char> code(size);
                if (SUCCEEDED(ps->lpVtbl->GetFunction(ps, code.data(), &size)))
                {
                    wchar_t path[MAX_PATH];
                    wcscpy_s(path, g_logPath);
                    wchar_t* slash = wcsrchr(path, L'\\');
                    if (slash)
                        swprintf(slash + 1, MAX_PATH - (slash + 1 - path), L"comfyatmos_ps_%p.bin", ps);
                    FILE* f = nullptr;
                    if (!_wfopen_s(&f, path, L"wb") && f)
                    {
                        fwrite(code.data(), 1, size, f);
                        fclose(f);
                        Log("        ps %p: %u bytes written to comfyatmos_ps_%p.bin", ps, size, ps);
                    }
                }
            }
        }
        if (rt)  rt->lpVtbl->Release(rt);
        if (tex) tex->lpVtbl->Release(tex);
        if (ps)  ps->lpVtbl->Release(ps);
    }

    // The water's held chunks (water.cpp): drawn now, as a pass of ours, if any are held and this is not a pass.
    void FlushWater(IDirect3DDevice9* dev)
    {
        if (g_inPass || !WaterPending())
            return;
        g_inPass = true;
        WaterFlush(dev);
        g_inPass = false;
    }

    // Whether a surface is at least half the back buffer each way: only such a target can hold the world, so a switch
    // away from a smaller one, or a copy out of it, is not the world's end (2026-10-14). Half, not equal: Full Screen
    // Glow's own target need not be the back buffer's size.
    bool ScreenSized(IDirect3DDevice9* dev, IDirect3DSurface9* s)
    {
        IDirect3DSurface9* bb = nullptr;
        if (!s || FAILED(dev->lpVtbl->GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb)
            return true;   // not known: as before
        D3DSURFACE_DESC a = {}, b = {};
        s->lpVtbl->GetDesc(s, &a);
        bb->lpVtbl->GetDesc(bb, &b);
        bb->lpVtbl->Release(bb);
        return a.Width * 2 >= b.Width && a.Height * 2 >= b.Height;
    }

    // Whether the viewport is smaller than half the back buffer each way (2026-10-14, the owner: a flash of all the
    // light at each druid form change). A model change has the client draw the portrait in the player frame again,
    // first in the frame, in a viewport of 64 x 64. Its first draw writes depth, and the sky's phase ended there,
    // before the sky: our clouds and the rays' copy of the sky were made over the portrait, and the rays shone
    // through the rain for that frame.
    bool SmallViewport(IDirect3DDevice9* dev)
    {
        D3DVIEWPORT9 vp = {};
        IDirect3DSurface9* bb = nullptr;
        if (FAILED(dev->lpVtbl->GetViewport(dev, &vp)) ||
            FAILED(dev->lpVtbl->GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb)
            return false;
        D3DSURFACE_DESC b = {};
        bb->lpVtbl->GetDesc(bb, &b);
        bb->lpVtbl->Release(bb);
        return vp.Width * 2 < b.Width || vp.Height * 2 < b.Height;
    }

    HRESULT STDMETHODCALLTYPE hkSetRenderTarget(IDirect3DDevice9* dev, DWORD idx, IDirect3DSurface9* s)
    {
        CheckDevice(dev);
        FlushWater(dev);
        // With Full Screen Glow the world is drawn into its own render target, and the first switch away
        // from it, still under the world's perspective projection, is where the world ends.
        if (idx == 0 && !g_inPass && !g_worldEnded && g_lastPersp && WorldBegun())
        {
            IDirect3DSurface9* cur = nullptr;
            dev->lpVtbl->GetRenderTarget(dev, 0, &cur);
            if (cur && cur != s && s != g_worldRt && ScreenSized(dev, cur))
                WorldEnded(dev, "render target switch");
            if (cur) cur->lpVtbl->Release(cur);
        }
        if (!g_inPass)
            FlushSpells(dev, kSpellsTarget);   // drawn into the target they were made for (spells.cpp)
        if (g_probe.active && !g_inPass)
            Log("  [draw %4u] SetRenderTarget %u -> %p", g_probe.draws, idx, s);
        return g_oSetRT(dev, idx, s);
    }

    HRESULT STDMETHODCALLTYPE hkStretchRect(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr,
                                            IDirect3DSurface9* dst, const RECT* dr, D3DTEXTUREFILTERTYPE f)
    {
        CheckDevice(dev);
        FlushWater(dev);
        if (g_probe.active && !g_inPass)
            Log("  [draw %4u] StretchRect     %p -> %p", g_probe.draws, src, dst);
        // With anti-aliasing on, Full Screen Glow cannot draw the world into its texture: a texture cannot be
        // multisampled. The world goes to the multisampled back buffer and is copied out here, and the glow
        // composite later paints over the whole back buffer. Anything drawn after this copy is lost, so a
        // copy of the world's own render target is where the world ends.
        if (!g_inPass && !g_worldEnded && g_lastPersp && src && WorldBegun())
        {
            IDirect3DSurface9* cur = nullptr;
            dev->lpVtbl->GetRenderTarget(dev, 0, &cur);
            // The whole of it, or half each way at least (2026-10-14, the owner: a flash of all the light at each druid
            // form change). A model change has the client draw the portrait again, into the back buffer before the
            // world, and copy a small rectangle of it out: with anti-aliasing on that copy was taken for the world's
            // end, after the portrait's 35 draws, and the effects ran before the world was drawn.
            bool most = true;
            if (sr)
            {
                D3DSURFACE_DESC sd = {};
                src->lpVtbl->GetDesc(src, &sd);
                most = (sr->right - sr->left) * 2 >= static_cast<LONG>(sd.Width) &&
                       (sr->bottom - sr->top) * 2 >= static_cast<LONG>(sd.Height);
            }
            if (cur == src && most && ScreenSized(dev, src))
                WorldEnded(dev, "world copied out");
            if (cur) cur->lpVtbl->Release(cur);
        }
        if (!g_inPass)
            FlushSpells(dev, kSpellsOther);
        return g_oStretchRect(dev, src, sr, dst, dr, f);
    }

    // The weather's particle draws in the probe (2026-10-12, the owner: the game's rain splashes show through the
    // water near the shore): every blended draw with a 256 x 256 texture (the splash, RainDropSplash01.blp, and the
    // mist are that size), with what DetailDraw leaves out after its first draws. 60 at most.
    void ProbeWeatherDraw(IDirect3DDevice9* dev, const char* kind, UINT pc, UINT nv)
    {
        static unsigned listed = 0;
        if (g_probe.draws == 0)
            listed = 0;   // a new probe
        if (listed >= 60)
            return;
        auto* d = dev->lpVtbl;
        DWORD blend = 0;
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return;
        IDirect3DBaseTexture9* tex = nullptr;
        d->GetTexture(dev, 0, &tex);
        if (!tex)
            return;
        D3DSURFACE_DESC td = {};
        const bool big = tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE &&
            SUCCEEDED(reinterpret_cast<IDirect3DTexture9*>(tex)->lpVtbl->GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(tex), 0, &td)) &&
            td.Width == 256 && td.Height == 256;
        if (big)
        {
            ++listed;
            DWORD src = 0, dst = 0, zen = 0, zw = 0, fvf = 0, atest = 0, aref = 0, cull = 0, fog = 0;
            d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
            d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
            d->GetRenderState(dev, D3DRS_ZENABLE, &zen);
            d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zw);
            d->GetRenderState(dev, D3DRS_ALPHATESTENABLE, &atest);
            d->GetRenderState(dev, D3DRS_ALPHAREF, &aref);
            d->GetRenderState(dev, D3DRS_CULLMODE, &cull);
            d->GetRenderState(dev, D3DRS_FOGENABLE, &fog);
            d->GetFVF(dev, &fvf);
            IDirect3DPixelShader9* ps = nullptr;
            d->GetPixelShader(dev, &ps);
            DWORD cop = 0, ca1 = 0, ca2 = 0, aop = 0, tci = 0;
            d->GetTextureStageState(dev, 0, D3DTSS_COLOROP, &cop);
            d->GetTextureStageState(dev, 0, D3DTSS_COLORARG1, &ca1);
            d->GetTextureStageState(dev, 0, D3DTSS_COLORARG2, &ca2);
            d->GetTextureStageState(dev, 0, D3DTSS_ALPHAOP, &aop);
            d->GetTextureStageState(dev, 0, D3DTSS_TEXCOORDINDEX, &tci);
            D3DMATRIX world = {};
            d->GetTransform(dev, D3DTS_WORLD, &world);
            Log("  [draw %4u] WEATHER? %s prims=%u verts=%u tex0=%p 256x256 fmt=%u ps=%p vs=%p fvf=0x%X "
                "blend %u/%u z=%u zw=%u atest=%u ref=%u cull=%u fog=%u stage0 cop=%u (%u,%u) aop=%u tci=0x%X "
                "world t=(%.1f %.1f %.1f)",
                g_probe.draws, kind, pc, nv, tex, static_cast<unsigned>(td.Format), ps, g_vshader, fvf, src, dst, zen,
                zw, atest, aref, cull, fog, cop, ca1, ca2, aop, tci, world.m[3][0], world.m[3][1], world.m[3][2]);
            if (ps) ps->lpVtbl->Release(ps);
        }
        tex->lpVtbl->Release(tex);
    }

    inline void CountDraw(IDirect3DDevice9* dev, const char* kind, D3DPRIMITIVETYPE prim, UINT pc,
                          bool indexed = false, UINT first = 0, UINT nv = 0, const void* upData = nullptr)
    {
        // Not the portrait's draws before the sky (SmallViewport): the sky's phase ends by the count too.
        if (!g_skyPhase || g_inPass || !SmallViewport(dev))
            g_frameDraws++;
        if (!g_worldEnded && !g_inPass && g_fogEnable && g_fog.haveColor && (g_fog.color & 0xFFFFFF))
            FogColourDraw(g_fog.color, pc);
        if (!g_probe.active)
            return;
        ProbeWeatherDraw(dev, kind, pc, nv);
        DetailDraw(dev, kind, prim, pc, indexed, first, nv, upData);
        g_probe.draws++;
        if (g_fogEnable)
        {
            g_probe.fogged++;
            if (g_vshader)
                g_probe.foggedVs++;
        }
    }

    // The sun in the sky. A probe of this client shows it as the first draw of the frame: a unit quad
    // (4 vertices, 2-triangle strip, centred on the origin) with an identity world matrix and depth writes
    // off, drawn under a special view matrix whose rotation is fixed and whose TRANSLATION is where the
    // sun sits in camera space. Projected through the ordinary world projection, it lands exactly on the
    // sun disc (measured: view[3] = (0.30, 5.00, 10.91) -> screen (0.52, 0.15), with the sun top centre).
    // So the quad's centre, origin * world * view, is the direction to the sun in camera space.
    //
    // At night the sky starts with a dozen model draws (stars, sky models) and then draws TWO such quads,
    // at draws 12 and 13 (probe, 01:00): Azeroth's two moons. So every quad of the sky phase is handed to
    // sun.cpp. Until 2026-09-28 only the first 8 draws were looked at, and at night the light kept the last direction it
    // had by day. Since 2026-10-14 the light comes from the clock's table (sunpath.cpp), not from these quads: the sky
    // draws only the quads in view. They are kept for [sun] measure and the probe.
    void NoteSkySun(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT pc, UINT nv)
    {
        // A quad, or near the horizon a quad cut in two at it, 4 triangles of 6 points, so the part below can
        // fade (2026-10-03: a moon 10 degrees up was drawn so, not matched, and let go while still in the sky).
        // The place is the sprite's camera offset, not its corners, so either shape gives the same place.
        const bool quad = pc == 2 && nv == 4, cut = pc == 4 && nv == 6;
        if (!g_skyPhase || g_inPass || g_frameDraws >= 48 || prim != D3DPT_TRIANGLESTRIP || !(quad || cut))
            return;

        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                if (fabsf(g_world.m[r][c] - (r == c ? 1.0f : 0.0f)) > 1e-3f)
                    return;
        const float* t = g_viewAll.m[3];
        if (t[0] * t[0] + t[1] * t[1] + t[2] * t[2] < 0.25f)
            return;                      // a camera without the sun's offset: not the sprite
        DWORD zwrite = 1;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        if (zwrite)
            return;

        const float origin[4] = { g_world.m[3][0], g_world.m[3][1], g_world.m[3][2], 1.0f };
        float v[4];
        Mul4(origin, g_viewAll, v);
        if (v[2] * v[2] + v[1] * v[1] + v[0] * v[0] < 1e-6f)
            return;
        // The texture's width tells the sun (128) from the moons (512, 256) in the probe and [sun] measure (2026-10-14).
        UINT texWidth = 0;
        IDirect3DBaseTexture9* tex = nullptr;
        dev->lpVtbl->GetTexture(dev, 0, &tex);
        if (tex)
        {
            D3DSURFACE_DESC d = {};
            if (tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE &&
                SUCCEEDED(((IDirect3DTexture9*)tex)->lpVtbl->GetLevelDesc((IDirect3DTexture9*)tex, 0, &d)))
                texWidth = d.Width;
            tex->lpVtbl->Release(tex);
        }
        SunSetView(v, texWidth);
        g_skySunSeen = true;
        if (g_probe.active)
            Log("  [draw %4u] SKY SUN        camera-space (%.3f %.3f %.3f)", g_probe.draws, v[0], v[1], v[2]);
    }

    // The lamp probe (lamps.cpp): the client's lights and its world draws, while a window is open.
    HRESULT STDMETHODCALLTYPE hkSetLight(IDirect3DDevice9* dev, DWORD index, const D3DLIGHT9* light)
    {
        if (!g_inPass)
            LampsSetLight(index, light, !g_worldEnded);
        SpellAboveShadowLight(index, light);
        return g_oSetLight(dev, index, light);
    }

    HRESULT STDMETHODCALLTYPE hkLightEnable(IDirect3DDevice9* dev, DWORD index, BOOL on)
    {
        if (!g_inPass)
            LampsLightEnable(index, on);
        SpellAboveShadowLightEnable(index, on);
        return g_oLightEnable(dev, index, on);
    }

    // State hooks the spell layer's shadow mirrors (spellabove.cpp). Every call is forwarded unchanged; the
    // shadow only records it, so a capture reads a draw's state from memory.
    HRESULT STDMETHODCALLTYPE hkSetTexture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex)
    {
        SpellAboveShadowTexture(stage, tex);
        return g_oSetTex(dev, stage, tex);
    }

    HRESULT STDMETHODCALLTYPE hkSetTextureStageState(IDirect3DDevice9* dev, DWORD stage, D3DTEXTURESTAGESTATETYPE st,
                                                     DWORD value)
    {
        SpellAboveShadowTSS(stage, st, value);
        return g_oSetTSS(dev, stage, st, value);
    }

    HRESULT STDMETHODCALLTYPE hkSetSamplerState(IDirect3DDevice9* dev, DWORD stage, D3DSAMPLERSTATETYPE st, DWORD value)
    {
        SpellAboveShadowSamp(stage, st, value);
        return g_oSetSamp(dev, stage, st, value);
    }

    HRESULT STDMETHODCALLTYPE hkSetFVF(IDirect3DDevice9* dev, DWORD fvf)
    {
        SpellAboveShadowFVF(fvf);
        return g_oSetFVF(dev, fvf);
    }

    HRESULT STDMETHODCALLTYPE hkSetVertexDeclaration(IDirect3DDevice9* dev, IDirect3DVertexDeclaration9* decl)
    {
        SpellAboveShadowDecl(decl);
        return g_oSetDecl(dev, decl);
    }

    HRESULT STDMETHODCALLTYPE hkSetPixelShaderConstantF(IDirect3DDevice9* dev, UINT reg, const float* data, UINT count)
    {
        SpellAboveShadowPSConst(reg, data, count);
        return g_oSetPSConstF(dev, reg, data, count);
    }

    HRESULT STDMETHODCALLTYPE hkSetStreamSource(IDirect3DDevice9* dev, UINT slot, IDirect3DVertexBuffer9* vb,
                                                UINT offset, UINT stride)
    {
        SpellAboveShadowStream(slot, vb, offset, stride);
        return g_oSetStream(dev, slot, vb, offset, stride);
    }

    HRESULT STDMETHODCALLTYPE hkSetIndices(IDirect3DDevice9* dev, IDirect3DIndexBuffer9* ib)
    {
        SpellAboveShadowIndices(ib);
        return g_oSetIndices(dev, ib);
    }

    HRESULT STDMETHODCALLTYPE hkSetViewport(IDirect3DDevice9* dev, const D3DVIEWPORT9* vp)
    {
        SpellAboveShadowViewport(vp);
        return g_oSetVp(dev, vp);
    }

    HRESULT STDMETHODCALLTYPE hkMultiplyTransform(IDirect3DDevice9* dev, D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m)
    {
        SpellAboveShadowResyncTransforms(dev);
        return g_oMulTransform(dev, st, m);
    }

    HRESULT STDMETHODCALLTYPE hkStateBlockApply(IDirect3DStateBlock9* sb)
    {
        SpellAboveShadowInvalidate(1);
        return g_oSBApply(sb);
    }

    void NoteLampDraw(IDirect3DDevice9* dev, bool indexed, UINT first, UINT nv, const void* up = nullptr,
                      UINT upStride = 0)
    {
        if (!LampsWanted() || g_inPass || g_skyPhase || g_worldEnded || !g_lastPersp)
            return;
        LampDraw d = { indexed, first, nv, up, upStride, &g_world,
                       static_cast<IDirect3DVertexShader9*>(g_vshader), g_fog.color };
        LampsDraw(dev, d);
    }

    // Spell lights (spelllight.cpp): every additive draw of the world phase is offered, so the spell effects
    // it knows (Shadow Bolt's hand and bolt, Drain Life's beam) can place their lights.
    void NoteSpellLightDraw(IDirect3DDevice9* dev, bool indexed, UINT first, UINT nv, const void* up = nullptr,
                            UINT upStride = 0)
    {
        if (!g_cfg.spelllight.enabled || g_inPass || g_skyPhase || g_worldEnded || !g_lastPersp)
            return;
        SpellLightNoteDraw(dev, indexed, first, nv, up, upStride);
    }

    // Our CPU time in the draw hooks (2026-10-06), while the bench or the frame log runs. The client's own draw
    // as it is passed on is the game's time, not ours, and so are our passes that a hook happens to run
    // (FireRays before the first UI draw), which time themselves: both are taken out.

    struct HookTimer
    {
        unsigned long long t0 = 0, sec0 = 0, fwd0 = 0;
        HookTimer()
        {
            if (!g_hookTiming)
                return;
            sec0 = BenchSectionTicks();
            fwd0 = g_fwdTicks;
            t0 = __rdtsc();
        }
        ~HookTimer()
        {
            if (!t0)
                return;
            const unsigned long long all = __rdtsc() - t0;
            const unsigned long long other = (BenchSectionTicks() - sec0) + (g_fwdTicks - fwd0);
            if (all > other)
                BenchCpuAddTicks(kCpuHooks, all - other);
        }
    };

    // A grass draw (grass.cpp): the client's draw with the wind shader in place of the fixed-function vertex work.
    // True when it was grass and is drawn.
    bool GrassTake(IDirect3DDevice9* dev, const GrassDrawArgs& d, HRESULT& hr)
    {
        if (g_inPass || g_vshader || g_worldEnded)
            return false;
        const unsigned long long t = g_hookTiming ? __rdtsc() : 0;
        if (!GrassDraw(dev, d, hr))
            return false;
        if (g_hookTiming)
            BenchCpuAddTicks(kCpuGrass, __rdtsc() - t);
        return true;
    }

    HRESULT FwdIdx(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, INT bvi, UINT mvi, UINT nv, UINT si, UINT pc)
    {
        if (!g_hookTiming)
            return g_oDrawIdxPrim(dev, prim, bvi, mvi, nv, si, pc);
        const unsigned long long t = __rdtsc();
        const HRESULT hr = g_oDrawIdxPrim(dev, prim, bvi, mvi, nv, si, pc);
        g_fwdTicks += __rdtsc() - t;
        return hr;
    }

    // The game's rain streaks, for [sky] hideRainStreaks (2026-10-11, the owner: screenshots of the weather show
    // nothing through them). DrawPrimitive through the client's rain shader, blended DESTCOLOR, SRCCOLOR with no
    // depth write, a 16 x 128 texture: as WaterNoteRain finds them, which counts them first, so the rain is still known.
    bool IsRainStreak(IDirect3DDevice9* dev)
    {
        auto* d = dev->lpVtbl;
        DWORD blend = 0, src = 0, dst = 0, zw = 1;
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return false;
        d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zw);
        if (src != D3DBLEND_DESTCOLOR || dst != D3DBLEND_SRCCOLOR || zw)
            return false;
        IDirect3DBaseTexture9* tex = nullptr;
        d->GetTexture(dev, 0, &tex);
        if (!tex)
            return false;
        D3DSURFACE_DESC td = {};
        const bool streak = tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE &&
            SUCCEEDED(reinterpret_cast<IDirect3DTexture9*>(tex)->lpVtbl->GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(tex), 0, &td)) &&
            td.Width == 16 && td.Height == 128;
        tex->lpVtbl->Release(tex);
        return streak;
    }

    // The game's rain clouds, for [sky] hideRainClouds (2026-10-11, the owner: "smoke" a few seconds after a shower
    // starts, over the land and the sky; over the flat white sky of [clouds] debug 2 it showed as grey puffs drifting
    // in front of everything). Two probes, dry and in rain, showed rain adds two draws. Besides the streaks there is a
    // second one through another vertex shader of the client's, blended DESTCOLOR, SRCCOLOR as the streaks are (so a
    // texel under mid grey darkens what is behind it), with no depth write, a 256 x 256 texture and FVF 0x142
    // (position, colour, one texture): 7 draws, 42,932 triangles a frame.
    bool IsRainCloud(IDirect3DDevice9* dev)
    {
        auto* d = dev->lpVtbl;
        DWORD blend = 0, src = 0, dst = 0, zw = 1, fvf = 0;
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return false;
        d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zw);
        if (src != D3DBLEND_DESTCOLOR || dst != D3DBLEND_SRCCOLOR || zw)
            return false;
        d->GetFVF(dev, &fvf);
        IDirect3DBaseTexture9* tex = nullptr;
        d->GetTexture(dev, 0, &tex);
        if (!tex)
            return false;
        D3DSURFACE_DESC td = {};
        const bool cloud = tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE &&
            SUCCEEDED(reinterpret_cast<IDirect3DTexture9*>(tex)->lpVtbl->GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(tex), 0, &td)) &&
            td.Width == 256 && td.Height == 256;
        tex->lpVtbl->Release(tex);
        if (cloud && fvf != 0x142 && g_probe.active)
            Log("  [draw %4u] RAIN CLOUDS?   the blend and the texture match, the FVF 0x%X does not", g_probe.draws, fvf);
        return cloud && fvf == 0x142;
    }

    // [sky] hideTexture (2026-10-11, a debugging tool): the game's draws whose first texture is at this address are
    // left out. The probe prints each draw's texture (tex0=...); the address holds until the client restarts. Never
    // our own passes.
    bool HiddenTexture(IDirect3DDevice9* dev, UINT pc)
    {
        if (!g_cfg.sky.hideTexture || g_inPass)
            return false;
        IDirect3DBaseTexture9* tex = nullptr;
        dev->lpVtbl->GetTexture(dev, 0, &tex);
        if (!tex)
            return false;
        const bool hide = static_cast<DWORD>(reinterpret_cast<uintptr_t>(tex)) == g_cfg.sky.hideTexture;
        tex->lpVtbl->Release(tex);
        if (hide && g_probe.active)
            Log("  [draw %4u] TEXTURE %08X left out ([sky] hideTexture, %u triangles)", g_probe.draws,
                g_cfg.sky.hideTexture, pc);
        return hide;
    }

    // The game's rain mist (2026-10-11, the owner: "smoke" over the land and the sky a couple of seconds after a
    // shower starts). Found by leaving out one draw at a time over the flat white sky of [clouds] debug 2: right
    // after the rain's own draws (the streaks and the 256 x 256 rain layer, both through the client's rain shaders,
    // blended DESTCOLOR, SRCCOLOR) the client turns its fog off and draws grey puffs: DrawIndexedPrimitive with no
    // shaders, alpha blended (SRCALPHA, INVSRCALPHA), no depth write, FVF 0x142 (position, colour, one texture), a
    // 256 x 256 texture, some 70 triangles. Leaving that texture out ([sky] hideTexture) took the smoke away. Its
    // address changes at each start, so the draw is known by its place instead: one of that form in the same frame as
    // a rain draw and after it, with no other draw between. Particles anywhere else (smoke from a chimney, a spell)
    // are not drawn right after the rain, and stay. [sky] hideRainMist = 0 draws it.
    uint64_t g_rainDrawFrame = ~0ull;   // the frame of the last rain draw, while nothing else has been drawn since

    bool IsRainDraw(IDirect3DDevice9* dev)
    {
        auto* d = dev->lpVtbl;
        DWORD blend = 0, src = 0, dst = 0, zw = 1;
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return false;
        d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zw);
        return src == D3DBLEND_DESTCOLOR && dst == D3DBLEND_SRCCOLOR && !zw;
    }

    // The mist by its texture (2026-10-12, the owner: "figure out what the smoke is", and why it was found on the fly).
    // It is textures\Weather\SnowMist01.blp, which WoW.exe names with its rain and snow textures (by
    // MapWeather.cpp): 256 x 256, DXT with 8-bit alpha. The first time a draw of the mist's form (below) binds a
    // texture, its top level is compared with the file's, once, and the answer kept. A match is left out in every
    // frame: as a shower starts and as it ends, the client draws the mist with no rain draw before it, and the place
    // after a rain draw missed it then. Until the file is read, or if the client's copy differs, the place alone.
    constexpr const char* kMistTexName = "textures\\Weather\\SnowMist01.blp";
    std::vector<uint8_t> g_mistTop;                           // the file's top level, as a D3D texture holds it
    int                  g_mistState = 0;                     // 0 not read yet, 1 read, -1 could not be read
    std::unordered_map<const void*, bool> g_mistTex;          // textures compared: whether each is the mist

    bool MistFileReady()
    {
        if (g_mistState == 0)
        {
            BlpData b;
            const int r = MapRequestTexture(kMistTexName, b);
            if (r > 0 && !b.levels.empty() && b.width == 256 && b.height == 256)
            {
                g_mistTop.swap(b.levels[0]);
                g_mistState = 1;
                Log("sky: the rain mist's texture %s read (%u bytes at the top level)", kMistTexName,
                    static_cast<unsigned>(g_mistTop.size()));
            }
            else if (r != 0)
            {
                g_mistState = -1;
                Log("sky: the rain mist's texture %s could not be read: the mist is found after a rain draw alone",
                    kMistTexName);
            }
        }
        return g_mistState > 0;
    }

    // The rain's splashes (2026-10-12): textures\Weather\RainDropSplash01.blp, 256 x 256, a palette with 1-bit alpha,
    // which the client holds as A4R4G4B4. Known by its pixels as the mist is, each channel within one step of the file's
    // (the client's rounding from 8 bits to 4 is not known), so that water.cpp can leave out the ones under the water.
    constexpr const char* kSplashTexName = "textures\\Weather\\RainDropSplash01.blp";
    std::vector<uint8_t> g_splashTop;                         // the file's top level, BGRA
    int                  g_splashState = 0;                   // 0 not read yet, 1 read, -1 could not be read
    std::unordered_map<const void*, bool> g_splashTex;        // textures compared: whether each is the splash

    void SplashFileReady()
    {
        if (g_splashState != 0)
            return;
        BlpData b;
        const int r = MapRequestTexture(kSplashTexName, b);
        if (r > 0 && !b.levels.empty() && b.width == 256 && b.height == 256 && b.format == 3)
        {
            g_splashTop.swap(b.levels[0]);
            g_splashState = 1;
            Log("water: the rain splash's texture %s read", kSplashTexName);
        }
        else if (r != 0)
        {
            g_splashState = -1;
            Log("water: the rain splash's texture %s could not be read: the game's splashes stay under the water",
                kSplashTexName);
        }
    }

    bool IsSplashTexture(IDirect3DTexture9* t)
    {
        const auto it = g_splashTex.find(t);
        if (it != g_splashTex.end())
            return it->second;
        bool same = false;
        D3DSURFACE_DESC desc = {};
        D3DLOCKED_RECT lr = {};
        if (SUCCEEDED(t->lpVtbl->GetLevelDesc(t, 0, &desc)) && desc.Format == D3DFMT_A4R4G4B4 && desc.Width == 256 &&
            desc.Height == 256 && g_splashTop.size() == 256u * 256u * 4u &&
            SUCCEEDED(t->lpVtbl->LockRect(t, 0, &lr, nullptr, D3DLOCK_READONLY)) && lr.pBits)
        {
            unsigned match = 0;
            for (UINT y = 0; y < 256; ++y)
            {
                const uint16_t* row = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(lr.pBits) +
                                                                        static_cast<size_t>(y) * lr.Pitch);
                for (UINT x = 0; x < 256; ++x)
                {
                    const uint8_t* f = &g_splashTop[(static_cast<size_t>(y) * 256 + x) * 4];   // B G R A
                    const uint16_t v = row[x];
                    const int got[4] = { v & 0xF, (v >> 4) & 0xF, (v >> 8) & 0xF, (v >> 12) & 0xF };
                    bool ok = true;
                    for (int ch = 0; ch < 4 && ok; ++ch)
                        ok = std::abs(got[ch] - f[ch] * 15 / 255) <= 1;
                    match += ok ? 1u : 0u;
                }
            }
            t->lpVtbl->UnlockRect(t, 0);
            same = match >= 256u * 256u * 98u / 100u;
            Log("water: texture %p, 256x256 A4R4G4B4: %u of 65536 texels as the rain splash's: %s", t, match,
                same ? "the splash, left out under the water" : "not the splash");
        }
        if (g_splashTex.size() < 256)
            g_splashTex[t] = same;
        return same;
    }

    // A fixed-function particle draw of the splash's form: vertex format 0x142, blended, no depth writes.
    bool IsParticle142(IDirect3DDevice9* dev)
    {
        auto* d = dev->lpVtbl;
        DWORD fvf = 0, blend = 0, zw = 1;
        d->GetFVF(dev, &fvf);
        if (fvf != 0x142)
            return false;
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zw);
        if (!blend || zw)
            return false;
        // In the world: a perspective projection. The UI's text is drawn in this form too, flat, after the world.
        D3DMATRIX proj = {};
        return SUCCEEDED(d->GetTransform(dev, D3DTS_PROJECTION, &proj)) && proj.m[2][3] != 0.0f;
    }

    // A draw of the splashes: fixed function, vertex format 0x142, blended, its texture the splash's.
    bool IsSplashDraw(IDirect3DDevice9* dev)
    {
        if (g_splashState <= 0 || g_vshader || g_inPass)   // the weather comes after the world's end
            return false;
        auto* d = dev->lpVtbl;
        DWORD fvf = 0;
        d->GetFVF(dev, &fvf);
        if (fvf != 0x142)
            return false;
        IDirect3DBaseTexture9* tex = nullptr;
        d->GetTexture(dev, 0, &tex);
        if (!tex)
            return false;
        const bool splash = tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE &&
                            IsSplashTexture(reinterpret_cast<IDirect3DTexture9*>(tex));
        tex->lpVtbl->Release(tex);
        return splash;
    }

    // A new device or a Reset: the textures compared may be gone, and their addresses taken by others.
    void ForgetMistTextures()
    {
        g_mistTex.clear();
        g_splashTex.clear();
    }

    // Whether the texture is the mist: its top level against the file's, once for each texture.
    bool IsMistTexture(IDirect3DTexture9* t)
    {
        const auto it = g_mistTex.find(t);
        if (it != g_mistTex.end())
            return it->second;
        bool same = false;
        D3DSURFACE_DESC desc = {};
        if (SUCCEEDED(t->lpVtbl->GetLevelDesc(t, 0, &desc)) &&
            (desc.Format == D3DFMT_DXT3 || desc.Format == D3DFMT_DXT5))
        {
            const UINT rowBytes = desc.Width / 4 * 16, rows = desc.Height / 4;
            D3DLOCKED_RECT lr = {};
            if (static_cast<size_t>(rowBytes) * rows == g_mistTop.size() &&
                SUCCEEDED(t->lpVtbl->LockRect(t, 0, &lr, nullptr, D3DLOCK_READONLY)) && lr.pBits)
            {
                same = true;
                for (UINT r = 0; r < rows && same; ++r)
                    same = memcmp(static_cast<const uint8_t*>(lr.pBits) + static_cast<size_t>(r) * lr.Pitch,
                                  g_mistTop.data() + static_cast<size_t>(r) * rowBytes, rowBytes) == 0;
                t->lpVtbl->UnlockRect(t, 0);
            }
        }
        if (g_mistTex.size() < 256)
            g_mistTex[t] = same;
        if (same)
            Log("sky: texture %p is the rain mist (SnowMist01.blp): left out in every frame", t);
        return same;
    }

    bool IsRainMistDraw(IDirect3DDevice9* dev)
    {
        if (g_vshader)
            return false;
        auto* d = dev->lpVtbl;
        IDirect3DPixelShader9* ps = nullptr;
        d->GetPixelShader(dev, &ps);
        if (ps)
        {
            ps->lpVtbl->Release(ps);
            return false;
        }
        DWORD blend = 0, src = 0, dst = 0, zw = 1, fvf = 0;
        d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return false;
        d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zw);
        d->GetFVF(dev, &fvf);
        if (src != D3DBLEND_SRCALPHA || dst != D3DBLEND_INVSRCALPHA || zw || fvf != 0x142)
            return false;
        IDirect3DBaseTexture9* tex = nullptr;
        d->GetTexture(dev, 0, &tex);
        if (!tex)
            return false;
        D3DSURFACE_DESC td = {};
        bool mist = tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE &&
            SUCCEEDED(reinterpret_cast<IDirect3DTexture9*>(tex)->lpVtbl->GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(tex), 0, &td)) &&
            td.Width == 256 && td.Height == 256;
        // By its pixels once the file is read; until then by its size and its place (the caller).
        if (mist && MistFileReady())
            mist = IsMistTexture(reinterpret_cast<IDirect3DTexture9*>(tex));
        tex->lpVtbl->Release(tex);
        return mist;
    }

    HRESULT STDMETHODCALLTYPE hkDrawPrimitive(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT sv, UINT pc)
    {
        HookTimer timer;
        FlushWater(dev);
        if (HiddenTexture(dev, pc))
            return S_OK;
        if (!g_inPass)
            g_rainDrawFrame = g_vshader && IsRainDraw(dev) ? g_frame : ~0ull;
        // The rain's 256 x 256 draw is its splashes (2026-10-12: left out in Debug View 33, every splash went). Those under
        // the water are dropped by our pixel shader (water.cpp, WaterRainSplashBegin); the view still leaves it all out.
        if (g_rainDrawFrame == g_frame)
        {
            IDirect3DBaseTexture9* tex = nullptr;
            dev->lpVtbl->GetTexture(dev, 0, &tex);
            D3DSURFACE_DESC td = {};
            const bool layer = tex && tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE &&
                SUCCEEDED(reinterpret_cast<IDirect3DTexture9*>(tex)->lpVtbl->GetLevelDesc(reinterpret_cast<IDirect3DTexture9*>(tex), 0, &td)) &&
                td.Width == 256 && td.Height == 256;
            if (g_probe.active && tex)
                Log("  [draw %4u] RAIN           %ux%u texture %p, format %u, %u triangles%s", g_probe.draws, td.Width,
                    td.Height, tex, static_cast<unsigned>(td.Format), pc,
                    !layer ? "" : g_cfg.water.debug == 12 ? ": the splashes, left out (Debug View 33)" :
                    ": the splashes, none under the water");
            if (tex)
                tex->lpVtbl->Release(tex);
            if (layer && g_cfg.water.debug == 12)
                return S_OK;
            if (layer && WaterRainSplashBegin(dev))
            {
                const HRESULT hr = g_oDrawPrim(dev, prim, sv, pc);
                WaterRainSplashEnd(dev);
                return hr;
            }
        }
        NoteSkySun(dev, prim, pc, VertsForPrims(prim, pc));
        NoteOrder(dev, "Draw", pc, VertsForPrims(prim, pc));
        if (WaterProbing() && !g_inPass && !g_worldEnded && !g_skyPhase)
            WaterProbeTexture(dev, "Draw", VertsForPrims(prim, pc), pc, g_frameDraws, false);
        if (!g_inPass)
            RecordDraw(dev, false, prim, static_cast<INT>(sv), 0, 0, 0, pc);
        NoteLampDraw(dev, false, sv, VertsForPrims(prim, pc));
        NoteSpellLightDraw(dev, false, sv, VertsForPrims(prim, pc));
        if (!g_inPass && g_vshader)
            WaterNoteRain(dev, pc);   // the game's rain, for the rings on the water (2026-10-05)
        MaybeFireRays(dev);
        CountDraw(dev, "DrawPrimitive", prim, pc, false, sv, VertsForPrims(prim, pc));
        if (!g_inPass && !g_skyPhase && !g_worldEnded)
            BodyMarkDraw(dev);
        {
            HRESULT hr = S_OK;
            const GrassDrawArgs grass = { false, prim, 0, 0, VertsForPrims(prim, pc), 0, sv, pc, &g_world, &g_viewAll,
                                          &g_projAll };
            if (GrassTake(dev, grass, hr))
                return hr;
        }
        if (g_cfg.sky.hideRainStreaks && !g_inPass && g_vshader && IsRainStreak(dev))
            return S_OK;   // not forwarded, whatever [general] enabled says: a tool for screenshots
        if (g_cfg.sky.hideRainClouds && !g_inPass && g_vshader && IsRainCloud(dev))
        {
            if (g_probe.active)
                Log("  [draw %4u] RAIN CLOUDS    left out ([sky] hideRainClouds, %u triangles)", g_probe.draws, pc);
            return S_OK;
        }
        if (HoldsSpells(dev))
        {
            g_inPass = true;   // the hold records the state through the device's setters
            const bool held = SpellsHoldDraw(dev, prim, sv, pc);
            g_inPass = false;
            if (held)
            {
                if (g_probe.active)
                    Log("  [draw %4u] HELD Draw          prims=%u verts=%u", g_probe.draws, pc, VertsForPrims(prim, pc));
                return S_OK;
            }
        }
        if (!g_hookTiming)
            return g_oDrawPrim(dev, prim, sv, pc);
        const unsigned long long t = __rdtsc();
        const HRESULT hr = g_oDrawPrim(dev, prim, sv, pc);
        g_fwdTicks += __rdtsc() - t;
        return hr;
    }

    // The clouds, by elimination. The same probe that found the sun shows the sky as the first three draws
    // of a frame: the sun quad, an untextured additive dome (the sky colour), then one textured,
    // alpha-blended strip of ~177 vertices: the cloud layer. All three leave depth writes off; the first
    // draw that turns them on is terrain, and ends the sky phase. So a cloud is: still in the sky phase,
    // blended, textured, a strip of more than 8 vertices (the sun is 4). The world matrix is deliberately
    // not tested: a first version required identity and never matched: the layer is rotated, or drawn
    // under whatever world the previous draw left behind. It is not forwarded: our clouds are drawn in its place
    // (clouds.cpp), or none with [sky] clouds = 0. [sky] gameClouds = 1 forwards it instead of ours.
    bool CloudsWanted()
    {
        return g_cfg.master && g_cfg.sky.clouds && !g_cfg.sky.gameClouds;
    }

    bool IsCloudDraw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT nv)
    {
        if (!g_skyPhase || g_inPass || SmallViewport(dev))   // the portrait: the sky has not been drawn yet
            return false;
        DWORD zwrite = 1;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        if (zwrite || g_frameDraws >= 48)      // 16 until the night sky's dozen extra draws (see NoteSkySun)
        {
            g_skyPhase = false;
            // A sky with no cloud layer (clouds.cpp): ours at its end, before the world.
            if (!g_cloudsDone && g_skySunSeen && CloudsWanted())
            {
                g_inPass = true;
                // The sky without our clouds, for [rays] skyOnly, as at the game's cloud draw. Until 2026-10-10
                // this path kept none, and the rays cast from the finished frame: our white clouds cast too.
                RaysBeforeClouds(dev);
                CloudsDraw(dev);
                g_inPass = false;
                if (g_probe.active)
                    Log("  [draw %4u] CLOUDS         ours, at the end of the sky (no cloud layer drawn)", g_probe.draws);
            }
            g_cloudsDone = true;
            return false;
        }
        if (prim != D3DPT_TRIANGLESTRIP || nv <= 8)
            return false;
        DWORD blend = 0;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return false;
        IDirect3DBaseTexture9* tex = nullptr;
        dev->lpVtbl->GetTexture(dev, 0, &tex);
        if (!tex)
            return false;                          // the untextured dome is the sky colour: keep it
        tex->lpVtbl->Release(tex);
        return true;
    }

    // A water draw. Measured in Stormwind harbour (2026-09-30): the sea is a run of about 400 draws, one per
    // chunk, each fixed-function, 81 vertices (a 9 x 9 grid), vertex format 0x212, through the client's water
    // pixel shader, alpha blended, with depth writes off. That shader is learnt from the 81-vertex draws, so
    // water in buildings, whose grids have other sizes, is taken too. kLiquidOther: a blended fixed-function
    // draw through another pixel shader, for the probe (lava or slime, if they have a shader of their own).
    // kCityWater (2026-10-03): water in a building, Stormwind's canals: vertex format 0x152, grids of 192 to 288
    // vertices, through another pixel shader, blended, depth writes off. The same draws carry a building's
    // lava and slime, so its texture has to look like water.
    // kClientWater (2026-12-26): the client's water drawn with the fixed-function pipeline (no pixel shader), as
    // the test client draws Stormwind's fountain basins and canals: vertex format 0x152, a grid of 64 vertices or
    // more, blended src alpha / one minus src alpha (not an additive glow), depth writes off (texture 4689A168,
    // 64x64, 200 triangles a draw). Our pass is not made for it (its shaders go with the client's shader water),
    // so the client keeps drawing it; but held additive draws made before it are drawn before it, as the client
    // drew them, so the fountain's spray stays under the water on every frame instead of waiting for the world's
    // end above it.
    enum LiquidKind { kNotLiquid, kLiquidOther, kWater, kCityWater, kClientWater };

    bool g_ffWaterLogged = false;

    LiquidKind WaterKind(IDirect3DDevice9* dev, UINT nv)
    {
        if (g_inPass || g_skyPhase || g_worldEnded || g_vshader)
            return kNotLiquid;
        DWORD blend = 0, zwrite = 1;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        if (zwrite)
            return kNotLiquid;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return kNotLiquid;
        IDirect3DPixelShader9* ps = nullptr;
        dev->lpVtbl->GetPixelShader(dev, &ps);
        if (ps)
            ps->lpVtbl->Release(ps);
        DWORD fvf = 0;
        dev->lpVtbl->GetFVF(dev, &fvf);
        if (!ps)
        {
            // The client's fixed-function water (the test client draws Stormwind's fountain basins and canals so,
            // 2026-12-26: vertex format 0x152, 200 triangles a chunk, blended src alpha / one minus src alpha,
            // depth writes off, texture 4689A168 64x64 whose colour is yellow: the blue is the vertices'). Its
            // texture is not water-coloured, so the colour test of WaterTextureIsWater (for the shader water we
            // draw ourselves) would leave it out; what tells it from the additive glows of the same format (the
            // lamps, dst ONE) is the blend: it darkens what is behind it.
            DWORD src = 0, dst = 0;
            dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &src);
            dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
            if (fvf == 0x152 && nv >= 64 && dst != D3DBLEND_ONE && dst != D3DBLEND_ZERO)
            {
                if (!g_ffWaterLogged)
                {
                    g_ffWaterLogged = true;
                    IDirect3DBaseTexture9* tex = nullptr;
                    dev->lpVtbl->GetTexture(dev, 0, &tex);
                    Log("water: the client's own water, drawn fixed-function (no pixel shader, vertex format 0x152, "
                        "%u vertices, blend %lu/%lu, texture %p): the client keeps it, held draws go under it", nv,
                        src, dst, tex);
                    if (tex) tex->lpVtbl->Release(tex);
                }
                return kClientWater;
            }
            return kNotLiquid;
        }
        if (fvf == 0x212 && nv == 81)
        {
            if (g_waterPs.size() < 16 && g_waterPs.insert(ps).second)
                Log("water: pixel shader %p draws the water", ps);
            return kWater;
        }
        if (g_waterPs.count(ps) != 0 && fvf == 0x212)
            return kWater;
        if (fvf == 0x152 && WaterTextureIsWater(dev))
            return kCityWater;
        return kLiquidOther;
    }

    // The water writes depth ([depth] waterDepth, 2026-09-30). The client draws it with depth writes off, so
    // every pass that reads depth saw what lay under it: in Stormwind harbour the open sea showed through the
    // fog that covered the ships in front of it. Depth writes go on for the draw and off after it: what the
    // client draws later behind the surface is then hidden by it, as under murky water.
    bool WaterWritesDepth()
    {
        return g_cfg.depth.waterDepth && VolumeActive();
    }

    // Whether the see-through rules below may take this draw: a stealthed unit's model, never the player's own
    // (ShadowIsStealthedUnitDraw, 2026-10-04). The client draws more than stealthed units as a depth pass and a
    // blended colour pass: a doodad fading in at distance (a Stormwind banner lost its lion to its own back
    // faces, a statue went see-through, 2026-10-02), the player's mount as the camera nears it, and any
    // creature the camera comes close to. Until 2026-10-04 the rule took any unit's model more than 4 yards
    // from the player: walking away from a horse at the Eastvale paddock brought the camera onto it, the
    // client faded it, and with its depth pass skipped and its depth writes off it flickered in see-through
    // triangles. The unit's stealth is its own flag (UNIT_BYTE1_FLAGS_CREEP), read with the units.
    bool SeeThroughUnit(IDirect3DDevice9* dev)
    {
        return ShadowIsStealthedUnitDraw(dev);
    }

    // A see-through model ([depth] seeThrough, 2026-09-30): a model (vertex shader) drawn alpha blended with
    // depth writes on. Measured on a stealthed lion: its batches (874, 338, 24 and 14 triangles, one texture)
    // were the only blended model draws writing depth in the frame, and absent with it off screen. Written,
    // its depth made the sun shadows and the light outline it. Depth writes go off for the draw: the passes
    // then see the ground behind it. A model drawn solid and then blended over itself already has its depth
    // from the solid pass. The grass is blended with depth writes too, but fixed-function: not taken.
    bool IsSeeThroughModel(IDirect3DDevice9* dev)
    {
        if (!g_cfg.depth.seeThrough || !g_vshader || g_inPass || g_skyPhase || g_worldEnded ||
            !VolumeActive())
            return false;
        DWORD zwrite = 0, blend = 0, src = 0, dst = 0;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        if (!zwrite)
            return false;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return false;
        dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        return src == D3DBLEND_SRCALPHA && dst == D3DBLEND_INVSRCALPHA && SeeThroughUnit(dev);
    }

    // A stealthed unit's layer (2026-10-04): blended without depth writes, after its colour pass. Drawn into the
    // scratch depth, it meets the unit's own depth as the client means, and shows on its nearest surface alone.
    bool IsStealthLayer(IDirect3DDevice9* dev)
    {
        if (!g_cfg.depth.seeThrough || !g_vshader || g_inPass || g_skyPhase || g_worldEnded ||
            !VolumeActive())
            return false;
        DWORD zwrite = 1, blend = 0;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        if (zwrite)
            return false;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        return blend && SeeThroughUnit(dev);
    }

    // The first of a see-through model's two passes ([depth] seeThrough, 2026-09-30): the client draws a
    // stealthed unit into depth alone (colour writes 0, depth writes on), then its colour blended over that,
    // so its own parts do not show through each other. Measured on the stealthed lions: each was that pair,
    // 4 draws and 4. The depth pass is what our passes saw, so it is not drawn: the shadows and the light see
    // the ground behind, and the shadow cache never records it. The colour pass, its depth writes off
    // (IsSeeThroughModel), then doubles up a little where a leg crosses the body.
    bool IsDepthOnlyModel(IDirect3DDevice9* dev)
    {
        if (!g_cfg.depth.seeThrough || !g_vshader || g_inPass || g_skyPhase || g_worldEnded ||
            !VolumeActive())
            return false;
        DWORD cw = 0xF, zwrite = 0;
        dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE, &cw);
        if (cw != 0)
            return false;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        return zwrite != 0 && SeeThroughUnit(dev);
    }

    // A stealthed unit's pass drawn into the scratch depth (depth.cpp, DepthScratchBegin), as the client means it.
    // False: no scratch, and the caller falls back to skipping the depth pass and the colour pass's depth writes.
    bool DrawStealthPass(IDirect3DDevice9* dev, char kind, D3DPRIMITIVETYPE prim, INT bvi, UINT mvi, UINT nv,
                         UINT si, UINT pc, HRESULT& hr)
    {
        const bool depthPass = kind == 'D';
        const bool copy = depthPass ? g_stealthPass != 1 : g_stealthPass == 0;
        g_inPass = true;   // our scene restart and depth binds pass straight through the hooks
        const bool ok = DepthScratchBegin(dev, copy);
        g_inPass = false;
        if (!ok)
            return false;
        g_stealthPass = depthPass ? 1 : 2;
        if (g_stealthOrderLen < static_cast<int>(sizeof(g_stealthOrder)) - 3)
        {
            if (copy)
                g_stealthOrder[g_stealthOrderLen++] = '+';
            g_stealthOrder[g_stealthOrderLen++] = kind;
            g_stealthOrder[g_stealthOrderLen] = 0;
        }
        hr = FwdIdx(dev, prim, bvi, mvi, nv, si, pc);
        g_inPass = true;
        DepthScratchEnd(dev);
        g_inPass = false;
        ++g_scratchDraws;
        return true;
    }

    HRESULT STDMETHODCALLTYPE hkDrawIndexedPrimitive(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, INT bvi,
                                                     UINT mvi, UINT nv, UINT si, UINT pc)
    {
        HookTimer timer;
        // The water's held chunks (water.cpp, WaterFlush): drawn before the first draw after them that is not water.
        if (!g_inPass && WaterPending())
        {
            const LiquidKind lk = WaterKind(dev, nv);
            if (lk != kWater && lk != kCityWater)
                FlushWater(dev);
        }
        if (HiddenTexture(dev, pc))
            return S_OK;
        if (!g_inPass && g_rainDrawFrame == g_frame)
        {
            if (IsRainMistDraw(dev))
            {
                if (g_cfg.master && g_cfg.sky.hideRainMist)
                {
                    if (g_probe.active)
                        Log("  [draw %4u] RAIN MIST      left out ([sky] hideRainMist, %u triangles)", g_probe.draws, pc);
                    return S_OK;   // the next one may be mist too: the frame stays marked
                }
            }
            else
                g_rainDrawFrame = ~0ull;
        }
        // The mist known by its texture, in any frame (above, IsMistTexture). The vertex format first: one call,
        // and few draws have the mist's.
        else if (!g_inPass && !g_vshader && g_mistState > 0 && g_cfg.master && g_cfg.sky.hideRainMist)
        {
            DWORD fvf = 0;
            dev->lpVtbl->GetFVF(dev, &fvf);
            if (fvf == 0x142 && IsRainMistDraw(dev))
            {
                if (g_probe.active)
                    Log("  [draw %4u] RAIN MIST      left out by its texture ([sky] hideRainMist, %u triangles)",
                        g_probe.draws, pc);
                return S_OK;
            }
        }
        if (IsDepthOnlyModel(dev))
        {
            ++g_depthOnlySkipped;
            HRESULT hr = S_OK;
            if (DrawStealthPass(dev, 'D', prim, bvi, mvi, nv, si, pc, hr))
                return hr;
            // No scratch: skipped, unless the camera is near your character ([depth] seeThroughNear), where a
            // stealthed character of yours would show its face through the back of its head.
            if (!g_ownFaded)
                return S_OK;
        }
        // The game's own lighthouse light ([lighthouse] hideGameLight, beacon.cpp): ours lights the lighthouses.
        if (g_vshader && !g_inPass && BeaconSkipsDraw(dev))
            return S_OK;
        // The game's own wake on the water ([water] gameWake, water.cpp): hidden, it is not drawn, recorded for
        // the shadows or marked as a body.
        if (!g_vshader && !g_inPass && !g_skyPhase && !g_worldEnded && g_cfg.master && g_cfg.water.enabled)
        {
            if (WaterGameWake(dev) && !g_cfg.water.gameWake)
                return S_OK;
            if (pc >= 100)
                WaterNoteHull(dev, g_world);   // a ship's hull, for its wake (2026-10-06)
        }
        NoteSkySun(dev, prim, pc, nv);
        const bool cloud = IsCloudDraw(dev, prim, nv);
        if (cloud)
        {
            g_inPass = true;
            RaysBeforeClouds(dev);           // [rays] skyOnly: the rays cast from the sky without its clouds
            g_inPass = false;
            g_cloudsDone = true;
        }
        // Ours in place of the game's layer ([sky] clouds), or none. [sky] gameClouds, or everything off: the game's.
        if (cloud && g_cfg.master && !g_cfg.sky.gameClouds)
        {
            if (CloudsWanted())
            {
                g_inPass = true;
                CloudsDraw(dev);
                g_inPass = false;
            }
            if (g_probe.active)
                Log("  [draw %4u] CLOUDS         the game's skipped (%u vertices), %s", g_probe.draws, nv,
                    CloudsWanted() ? "ours drawn" : "none drawn");
            CountDraw(dev, "DrawIndexed", prim, pc, true, static_cast<UINT>(bvi) + mvi, nv);
            return S_OK;
        }
        NoteOrder(dev, "Indexed", pc, nv);
        if (!g_inPass)
            RecordDraw(dev, true, prim, bvi, mvi, nv, si, pc);
        NoteLampDraw(dev, true, static_cast<UINT>(bvi) + mvi, nv);
        NoteSpellLightDraw(dev, true, static_cast<UINT>(bvi) + mvi, nv);
        MaybeFireRays(dev);
        CountDraw(dev, "DrawIndexed", prim, pc, true, static_cast<UINT>(bvi) + mvi, nv);
        if (!g_inPass && !g_skyPhase && !g_worldEnded)
            BodyMarkDraw(dev);   // the stencil mark of a body (bodymask.cpp)
        if (IsSeeThroughModel(dev))
        {
            ++g_seeThroughDraws;
            HRESULT hr = S_OK;
            if (DrawStealthPass(dev, 'C', prim, bvi, mvi, nv, si, pc, hr))
                return hr;
            if (g_ownFaded)
                return FwdIdx(dev, prim, bvi, mvi, nv, si, pc);
            dev->lpVtbl->SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
            hr = FwdIdx(dev, prim, bvi, mvi, nv, si, pc);
            dev->lpVtbl->SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
            return hr;
        }
        if (g_stealthPass != 0 && IsStealthLayer(dev))
        {
            HRESULT hr = S_OK;
            if (DrawStealthPass(dev, 'L', prim, bvi, mvi, nv, si, pc, hr))
                return hr;
        }
        // The game's rain splashes: those under the water left out by a pixel shader (water.cpp, WaterSplashBegin).
        // Debug View 33 (water debug 12): every fixed-function particle of the splash's form, red under the water and
        // green above, with no texture check (2026-10-12, the owner: "make me a debug view so i can see what your
        // trying to hide").
        const bool particleView = g_cfg.water.debug == 12 && !g_vshader && !g_inPass && IsParticle142(dev);
        if ((particleView || IsSplashDraw(dev)) && WaterSplashBegin(dev, particleView))
        {
            if (g_probe.active)
                Log("  [draw %4u] RAIN SPLASHES  through the splash shader: none under the water (%u triangles)",
                    g_probe.draws, pc);
            const HRESULT hr = FwdIdx(dev, prim, bvi, mvi, nv, si, pc);
            WaterSplashEnd(dev);
            return hr;
        }
        const LiquidKind liquid = WaterKind(dev, nv);
        const bool isWater = liquid == kWater || liquid == kCityWater;
        if (liquid == kClientWater)
            FlushSpells(dev, kSpellsWater);   // held draws made before the client's water go under it, as it drew them
        if (!g_inPass && !g_skyPhase && !g_worldEnded && (isWater || WaterProbing()))
            WaterProbeTexture(dev, "Indexed", nv, pc, g_frameDraws, isWater);
        if (liquid == kLiquidOther || isWater)
        {
            const WaterChunk chunk = { prim, bvi, mvi, nv, si, pc, &g_world, &g_viewAll, &g_projAll,
                                       liquid == kCityWater };
            WaterProbeDraw(dev, chunk, g_frameDraws, isWater);
            // [water] debug 6 (Debug View 21): the game's own liquid draws as they really reach the screen, in a
            // flat colour, and none of ours: red for water, magenta for any other blended liquid-like draw. A
            // chunk our pass hides from the game is not drawn at all, so it shows the bed.
            if (g_cfg.water.debug == 6 && g_cfg.master && g_cfg.water.enabled)
            {
                if (isWater)
                {
                    FlushSpells(dev, kSpellsWater);   // drawn before our water, as in the pass (see below)
                    g_inPass = true;
                    WaterBeforeDraw(dev, chunk);
                    g_inPass = false;
                    if (WaterHidesGame())
                        return S_OK;
                }
                IDirect3DPixelShader9* flat = WaterFlatShader(dev, isWater);
                IDirect3DPixelShader9* old = nullptr;
                dev->lpVtbl->GetPixelShader(dev, &old);
                g_inPass = true;
                if (flat)
                    dev->lpVtbl->SetPixelShader(dev, flat);
                const HRESULT hr = FwdIdx(dev, prim, bvi, mvi, nv, si, pc);
                dev->lpVtbl->SetPixelShader(dev, old);
                g_inPass = false;
                if (old) old->lpVtbl->Release(old);
                return hr;
            }
            if (isWater)
            {
                // Our water pass is drawn over the world at the water draw (water.cpp, WaterFlush), the held chunks
                // together at the first draw after them that is not water. A held draw was held only when no chunk
                // was pending (a chunk is flushed before any draw that is not water), so every held draw here was
                // made before this water: drawn now, it lies under our water, as it lay under the game's water
                // before. Held to the world's end, a draw made before the water was drawn over it: the fountain's
                // spray lit the basin in most frames, and the frames that drew it early before a write to its
                // buffer stayed dark: the basin blinked white and dark frame by frame. With the camera under the
                // water our pass draws nothing (the shader clips at the surface) and the game's water is drawn
                // right after, so flushing here still puts these draws under it.
                FlushSpells(dev, kSpellsWater);
                // The foam (water.cpp): the depth under the water is copied before the first draw, and the foam
                // drawn over each chunk after the client's.
                const unsigned long long w0 = g_hookTiming ? __rdtsc() : 0;
                g_inPass = true;
                WaterBeforeDraw(dev, chunk);
                g_inPass = false;
                const unsigned long long w1 = g_hookTiming ? __rdtsc() : 0;
                const bool depth = WaterWritesDepth();
                if (depth)
                    dev->lpVtbl->SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
                const HRESULT hr = WaterHidesGame() ? S_OK : FwdIdx(dev, prim, bvi, mvi, nv, si, pc);
                if (depth)
                    dev->lpVtbl->SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
                const unsigned long long w2 = g_hookTiming ? __rdtsc() : 0;
                g_inPass = true;
                WaterAfterDraw(dev, chunk, g_oDrawIdxPrim);
                g_inPass = false;
                if (g_hookTiming)
                    BenchCpuAddTicks(kCpuWater, (w1 - w0) + (__rdtsc() - w2));
                return hr;
            }
        }
        {
            HRESULT hr = S_OK;
            const GrassDrawArgs grass = { true, prim, bvi, mvi, nv, si, 0, pc, &g_world, &g_viewAll, &g_projAll };
            if (GrassTake(dev, grass, hr))
                return hr;
        }
        if (HoldsSpells(dev))
        {
            g_inPass = true;   // the hold records the state through the device's setters
            const bool held = SpellsHoldIdx(dev, prim, bvi, mvi, nv, si, pc);
            g_inPass = false;
            if (held)
            {
                if (g_probe.active)
                    Log("  [draw %4u] HELD DrawIndexed   prims=%u verts=%u", g_probe.draws, pc, nv);
                return S_OK;
            }
        }
        return FwdIdx(dev, prim, bvi, mvi, nv, si, pc);
    }

    HRESULT STDMETHODCALLTYPE hkDrawPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT pc,
                                                const void* data, UINT stride)
    {
        FlushWater(dev);
        NoteOrder(dev, "UP", pc, VertsForPrims(prim, pc));
        if (WaterProbing() && !g_inPass && !g_worldEnded && !g_skyPhase)
            WaterProbeTexture(dev, "UP", VertsForPrims(prim, pc), pc, g_frameDraws, false);
        NoteLampDraw(dev, false, 0, VertsForPrims(prim, pc), data, stride);
        NoteSpellLightDraw(dev, false, 0, VertsForPrims(prim, pc), data, stride);
        MaybeFireRays(dev);
        CountDraw(dev, "DrawPrimitiveUP", prim, pc, false, 0, VertsForPrims(prim, pc), data);
        if (HoldsSpells(dev))
        {
            g_inPass = true;   // the hold records the state through the device's setters
            const bool held = SpellsHoldUP(dev, prim, pc, VertsForPrims(prim, pc), data, stride);
            g_inPass = false;
            if (held)
            {
                if (g_probe.active)
                    Log("  [draw %4u] HELD DrawUP        prims=%u verts=%u", g_probe.draws, pc, VertsForPrims(prim, pc));
                return S_OK;
            }
        }
        return g_oDrawPrimUP(dev, prim, pc, data, stride);
    }

    HRESULT STDMETHODCALLTYPE hkDrawIndexedPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT mvi,
                                                       UINT nv, UINT pc, const void* idx, D3DFORMAT fmt,
                                                       const void* data, UINT stride)
    {
        FlushWater(dev);
        NoteOrder(dev, "IndexedUP", pc, nv);
        if (WaterProbing() && !g_inPass && !g_worldEnded && !g_skyPhase)
            WaterProbeTexture(dev, "IndexedUP", nv, pc, g_frameDraws, false);
        NoteLampDraw(dev, true, mvi, nv, data, stride);
        NoteSpellLightDraw(dev, true, mvi, nv, data, stride);
        MaybeFireRays(dev);
        CountDraw(dev, "DrawIndexedUP", prim, pc, true, 0, nv, data);
        if (HoldsSpells(dev))
        {
            g_inPass = true;   // the hold records the state through the device's setters
            const bool held = SpellsHoldIdxUP(dev, prim, mvi, nv, pc, idx, fmt, data, stride);
            g_inPass = false;
            if (held)
            {
                if (g_probe.active)
                    Log("  [draw %4u] HELD DrawIndexedUP prims=%u verts=%u", g_probe.draws, pc, nv);
                return S_OK;
            }
        }
        return g_oDrawIdxPrimUP(dev, prim, mvi, nv, pc, idx, fmt, data, stride);
    }

    // ---------------------------------------------------------------------------------------------
    // attaching to DXVK

    // True once an old comfygrass.dll has patched the last slot it installs (DrawIndexedPrimitive, see its
    // PatchDevice), so the two installers never have VirtualProtect open on the same page at once and
    // comfyatmos lands outermost. comfyatmos draws the grass itself since 2026-10-06 (grass.cpp).
    bool WaitForComfygrass(IDirect3DDevice9Vtbl* v)
    {
        HMODULE grass = GetModuleHandleA("comfygrass.dll");
        if (!grass)
        {
            Log("comfygrass.dll not loaded (comfyatmos draws the grass), patching straight away");
            return true;
        }

        const double t0 = Now();
        for (;;)
        {
            HMODULE owner = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(v->DrawIndexedPrimitive), &owner);
            if (owner == grass)
            {
                Log("comfygrass patched first (waited %.0f ms), chaining on top of it",
                    1000.0 * (Now() - t0));
                return true;
            }
            if ((Now() - t0) * 1000.0 > g_cfg.chainWaitMs)
            {
                Log("comfygrass is loaded but never patched within %d ms; patching anyway", g_cfg.chainWaitMs);
                return false;
            }
            Sleep(20);
        }
    }

    void PatchVtable(IDirect3DDevice9Vtbl* v)
    {
        const bool ok =
            HookSlot(reinterpret_cast<void**>(&v->Present),                &hkPresent,                reinterpret_cast<void**>(&g_oPresent))       &&
            HookSlot(reinterpret_cast<void**>(&v->BeginScene),             &hkBeginScene,             reinterpret_cast<void**>(&g_oBeginScene))    &&
            HookSlot(reinterpret_cast<void**>(&v->SetDepthStencilSurface), &hkSetDepthStencilSurface, reinterpret_cast<void**>(&g_oSetDS))         &&
            HookSlot(reinterpret_cast<void**>(&v->Reset),                  &hkReset,                  reinterpret_cast<void**>(&g_oReset))         &&
            HookSlot(reinterpret_cast<void**>(&v->SetRenderState),         &hkSetRenderState,         reinterpret_cast<void**>(&g_oSetRS))         &&
            HookSlot(reinterpret_cast<void**>(&v->SetTransform),           &hkSetTransform,           reinterpret_cast<void**>(&g_oSetTransform))  &&
            HookSlot(reinterpret_cast<void**>(&v->SetRenderTarget),        &hkSetRenderTarget,        reinterpret_cast<void**>(&g_oSetRT))         &&
            HookSlot(reinterpret_cast<void**>(&v->StretchRect),            &hkStretchRect,            reinterpret_cast<void**>(&g_oStretchRect))   &&
            HookSlot(reinterpret_cast<void**>(&v->SetVertexShader),        &hkSetVertexShader,        reinterpret_cast<void**>(&g_oSetVS))         &&
            HookSlot(reinterpret_cast<void**>(&v->SetPixelShader),         &hkSetPixelShader,         reinterpret_cast<void**>(&g_oSetPS))         &&
            HookSlot(reinterpret_cast<void**>(&v->SetVertexShaderConstantF), &hkSetVertexShaderConstantF, reinterpret_cast<void**>(&g_oSetVSConstF)) &&
            HookSlot(reinterpret_cast<void**>(&v->SetLight),               &hkSetLight,               reinterpret_cast<void**>(&g_oSetLight))      &&
            HookSlot(reinterpret_cast<void**>(&v->LightEnable),            &hkLightEnable,            reinterpret_cast<void**>(&g_oLightEnable))   &&
            HookSlot(reinterpret_cast<void**>(&v->DrawPrimitive),          &hkDrawPrimitive,          reinterpret_cast<void**>(&g_oDrawPrim))      &&
            HookSlot(reinterpret_cast<void**>(&v->DrawIndexedPrimitive),   &hkDrawIndexedPrimitive,   reinterpret_cast<void**>(&g_oDrawIdxPrim))   &&
            HookSlot(reinterpret_cast<void**>(&v->DrawPrimitiveUP),        &hkDrawPrimitiveUP,        reinterpret_cast<void**>(&g_oDrawPrimUP))    &&
            HookSlot(reinterpret_cast<void**>(&v->DrawIndexedPrimitiveUP), &hkDrawIndexedPrimitiveUP, reinterpret_cast<void**>(&g_oDrawIdxPrimUP)) &&
            HookSlot(reinterpret_cast<void**>(&v->SetTexture),             &hkSetTexture,             reinterpret_cast<void**>(&g_oSetTex))        &&
            HookSlot(reinterpret_cast<void**>(&v->SetTextureStageState),   &hkSetTextureStageState,   reinterpret_cast<void**>(&g_oSetTSS))        &&
            HookSlot(reinterpret_cast<void**>(&v->SetSamplerState),        &hkSetSamplerState,        reinterpret_cast<void**>(&g_oSetSamp))       &&
            HookSlot(reinterpret_cast<void**>(&v->SetFVF),                 &hkSetFVF,                 reinterpret_cast<void**>(&g_oSetFVF))        &&
            HookSlot(reinterpret_cast<void**>(&v->SetVertexDeclaration),   &hkSetVertexDeclaration,   reinterpret_cast<void**>(&g_oSetDecl))       &&
            HookSlot(reinterpret_cast<void**>(&v->SetPixelShaderConstantF), &hkSetPixelShaderConstantF, reinterpret_cast<void**>(&g_oSetPSConstF)) &&
            HookSlot(reinterpret_cast<void**>(&v->SetStreamSource),        &hkSetStreamSource,        reinterpret_cast<void**>(&g_oSetStream))     &&
            HookSlot(reinterpret_cast<void**>(&v->SetIndices),             &hkSetIndices,             reinterpret_cast<void**>(&g_oSetIndices))    &&
            HookSlot(reinterpret_cast<void**>(&v->SetViewport),            &hkSetViewport,            reinterpret_cast<void**>(&g_oSetVp))         &&
            HookSlot(reinterpret_cast<void**>(&v->MultiplyTransform),      &hkMultiplyTransform,      reinterpret_cast<void**>(&g_oMulTransform));

        Log("device %s (vtable %p, SetRenderState orig=%p)", ok ? "hooked" : "HOOK FAILED", v, g_oSetRS);
        if (ok)
        {
            GrassAttach({ g_oDrawPrim, g_oDrawIdxPrim, g_oSetVS, g_oSetVSConstF });
            SpellsAttach({ g_oDrawPrim, g_oDrawIdxPrim, g_oDrawPrimUP, g_oDrawIdxPrimUP });
            TimeAttach();
        }
    }

    // Every IDirect3DStateBlock9 shares one vtable, so one patch covers the mod's own blocks and the client's:
    // an Apply restores device state behind the state hooks, and the spell shadow must re-read the device on
    // its next capture.
    void PatchStateBlockVtable(IDirect3DDevice9* dev)
    {
        IDirect3DStateBlock9* sb = nullptr;
        if (FAILED(dev->lpVtbl->CreateStateBlock(dev, D3DSBT_ALL, &sb)) || !sb)
        {
            Log("state block vtable: CreateStateBlock failed, the spell shadow is not told of Apply");
            return;
        }
        auto* sv = const_cast<IDirect3DStateBlock9Vtbl*>(sb->lpVtbl);
        const bool ok = HookSlot(reinterpret_cast<void**>(&sv->Apply), &hkStateBlockApply,
                                 reinterpret_cast<void**>(&g_oSBApply));
        Log("state block vtable %s (Apply orig=%p)", ok ? "hooked" : "HOOK FAILED", g_oSBApply);
        sb->lpVtbl->Release(sb);
    }

    using Direct3DCreate9Fn = IDirect3D9*(WINAPI*)(UINT);

    // Every buffer DXVK hands out shares one class vtable, the same as its devices, so one patch catches
    // every write the client makes. Ours are all read-only locks, and those are left alone.
    using LockVBFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVertexBuffer9*, UINT, UINT, void**, DWORD);
    using LockIBFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DIndexBuffer9*, UINT, UINT, void**, DWORD);
    LockVBFn g_oLockVB = nullptr;
    LockIBFn g_oLockIB = nullptr;

    // A write into a buffer a held water chunk reads (water.cpp, WaterPendingUses): the held chunks are drawn first.
    // Turning the camera, the client writes the chunks coming into view into its shared water buffers.
    // The held additive draws (spells.cpp) drawn before the client writes to a buffer one of them reads. A write with
    // D3DLOCK_NOOVERWRITE leaves alone what the client has drawn from, by its promise.
    template <typename Buffer> void FlushSpellsBefore(Buffer* self, DWORD flags)
    {
        if ((flags & (D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE)) || g_inPass || !SpellsPending() || !SpellsPendingUses(self))
            return;
        IDirect3DDevice9* dev = nullptr;
        if (SUCCEEDED(self->lpVtbl->GetDevice(self, &dev)) && dev)
        {
            FlushSpells(dev, kSpellsBufferWrite);
            dev->lpVtbl->Release(dev);
        }
    }

    template <typename Buffer> void FlushWaterBefore(Buffer* self, DWORD flags)
    {
        if ((flags & D3DLOCK_READONLY) || g_inPass || !WaterPending() || !WaterPendingUses(self))
            return;
        IDirect3DDevice9* dev = nullptr;
        if (SUCCEEDED(self->lpVtbl->GetDevice(self, &dev)) && dev)
        {
            // Drawn first whatever the range (2026-10-11): with the held chunks drawn after a write to another part of
            // the buffer, the water flickered and the frame took up to 330 ms while the camera turned.
            FlushWater(dev);
            dev->lpVtbl->Release(dev);
        }
    }

    HRESULT STDMETHODCALLTYPE hkLockVB(IDirect3DVertexBuffer9* self, UINT offset, UINT size, void** data, DWORD flags)
    {
        FlushWaterBefore(self, flags);
        FlushSpellsBefore(self, flags);
        if (!(flags & D3DLOCK_READONLY))
            ShadowNoteBufferWrite(self, offset, size);
        const unsigned long long t = BenchTiming() ? __rdtsc() : 0;
        const HRESULT hr = g_oLockVB(self, offset, size, data, flags);
        if (t)
            BenchCpuAddTicks(kCpuLocks, __rdtsc() - t);
        return hr;
    }

    HRESULT STDMETHODCALLTYPE hkLockIB(IDirect3DIndexBuffer9* self, UINT offset, UINT size, void** data, DWORD flags)
    {
        FlushWaterBefore(self, flags);
        FlushSpellsBefore(self, flags);
        if (!(flags & D3DLOCK_READONLY))
            ShadowNoteBufferWrite(self, offset, size);
        const unsigned long long t = BenchTiming() ? __rdtsc() : 0;
        const HRESULT hr = g_oLockIB(self, offset, size, data, flags);
        if (t)
            BenchCpuAddTicks(kCpuLocks, __rdtsc() - t);
        return hr;
    }

    void PatchBufferVtables(IDirect3DDevice9* dev)
    {
        bool vbOk = false, ibOk = false;
        IDirect3DVertexBuffer9* vb = nullptr;
        if (SUCCEEDED(dev->lpVtbl->CreateVertexBuffer(dev, 64, 0, 0, D3DPOOL_DEFAULT, &vb, nullptr)) && vb)
        {
            auto* v = const_cast<IDirect3DVertexBuffer9Vtbl*>(vb->lpVtbl);
            HookSlot(reinterpret_cast<void**>(&v->Lock), &hkLockVB, reinterpret_cast<void**>(&g_oLockVB));
            vbOk = g_oLockVB != nullptr;
            vb->lpVtbl->Release(vb);
        }
        IDirect3DIndexBuffer9* ib = nullptr;
        if (SUCCEEDED(dev->lpVtbl->CreateIndexBuffer(dev, 64, 0, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr)) && ib)
        {
            auto* v = const_cast<IDirect3DIndexBuffer9Vtbl*>(ib->lpVtbl);
            HookSlot(reinterpret_cast<void**>(&v->Lock), &hkLockIB, reinterpret_cast<void**>(&g_oLockIB));
            ibOk = g_oLockIB != nullptr;
            ib->lpVtbl->Release(ib);
        }
        Log("buffer locks %s (vertex orig=%p, index orig=%p)", vbOk && ibOk ? "hooked" : "HOOK FAILED",
            g_oLockVB, g_oLockIB);
    }

    // A throwaway device names DXVK's shared device vtable; see comfygrass's AttachToDxvk for the why.
    bool AttachToDxvk()
    {
        HMODULE d3d9 = GetModuleHandleA("d3d9.dll");
        if (!d3d9)
            d3d9 = LoadLibraryA("d3d9.dll");
        if (!d3d9)
        {
            Log("FATAL: no d3d9.dll in this process");
            return false;
        }

        // Our hooks live in DXVK's vtable, so it must never unload under us.
        HMODULE pin = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"d3d9.dll", &pin);

        auto create = reinterpret_cast<Direct3DCreate9Fn>(GetProcAddress(d3d9, "Direct3DCreate9"));
        if (!create)
        {
            Log("FATAL: d3d9.dll at %p has no Direct3DCreate9", d3d9);
            return false;
        }

        IDirect3D9* d3d = create(D3D_SDK_VERSION);
        if (!d3d)
        {
            Log("FATAL: Direct3DCreate9 returned null");
            return false;
        }

        WNDCLASSEXA wc = {};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = DefWindowProcA;
        wc.hInstance     = GetModuleHandleA(nullptr);
        wc.lpszClassName = "comfyatmos_probe";
        RegisterClassExA(&wc);
        HWND wnd = CreateWindowExA(0, wc.lpszClassName, "", WS_OVERLAPPED, 0, 0, 1, 1,
                                   nullptr, nullptr, wc.hInstance, nullptr);

        D3DPRESENT_PARAMETERS pp = {};
        pp.Windowed         = TRUE;
        pp.SwapEffect       = D3DSWAPEFFECT_DISCARD;
        pp.BackBufferFormat = D3DFMT_UNKNOWN;
        pp.BackBufferWidth  = 1;
        pp.BackBufferHeight = 1;
        pp.hDeviceWindow    = wnd;

        IDirect3DDevice9* probe = nullptr;
        HRESULT hr = d3d->lpVtbl->CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd,
                                               D3DCREATE_SOFTWARE_VERTEXPROCESSING |
                                               D3DCREATE_NOWINDOWCHANGES, &pp, &probe);
        if (FAILED(hr) || !probe)
        {
            Log("FATAL: probe CreateDevice failed hr=0x%08X", hr);
            d3d->lpVtbl->Release(d3d);
            if (wnd) DestroyWindow(wnd);
            return false;
        }

        // The old name of this DLL (comfyfog.dll until v0.10.0-alpha, 2026-10-06) still in dlls.txt: two copies would
        // hook every call twice and draw each effect twice, so this one stays off. Checked here, after the device,
        // which takes a few hundred ms: VanillaFixes has loaded every DLL in dlls.txt by then.
        if (GetModuleHandleA("comfyfog.dll"))
        {
            Log("comfyfog.dll is loaded too: it is this mod under its old name. comfyatmos.dll stays off this run. Take "
                "the line comfyfog.dll out of dlls.txt, delete comfyfog.dll and dlls.txt.cache.");
            probe->lpVtbl->Release(probe);
            d3d->lpVtbl->Release(d3d);
            if (wnd) DestroyWindow(wnd);
            UnregisterClassA(wc.lpszClassName, wc.hInstance);
            return false;
        }

        // The vtable is static data inside the pinned d3d9.dll, so it outlives the device.
        auto* v = const_cast<IDirect3DDevice9Vtbl*>(probe->lpVtbl);
        PatchBufferVtables(probe);
        PatchStateBlockVtable(probe);

        probe->lpVtbl->Release(probe);
        d3d->lpVtbl->Release(d3d);
        if (wnd)
            DestroyWindow(wnd);
        UnregisterClassA(wc.lpszClassName, wc.hInstance);

        WaitForComfygrass(v);
        PatchVtable(v);
        return true;
    }

    // Deletes a shader cache folder an older version left in the client folder: its .cso files, a .tmp a write did
    // not finish, then the folder. Nothing else is touched, so a folder holding anything else stays.
    void RemoveOldCache(const wchar_t* dir)
    {
        const wchar_t* patterns[] = {L"\\*.cso", L"\\*.tmp"};
        for (const wchar_t* p : patterns)
        {
            const std::wstring base = dir;
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW((base + p).c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE)
                continue;
            do
                DeleteFileW((base + L"\\" + fd.cFileName).c_str());
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryW(dir);
    }

    // Off the loader lock: DllMain must not load libraries or create devices.
    DWORD WINAPI AttachThread(LPVOID)
    {
        const double t0 = Now();
        const bool ok = AttachToDxvk();
        InterlockedExchange(&g_attaching, 0);
        Log("attach %s in %.0f ms", ok ? "succeeded" : "FAILED", 1000.0 * (Now() - t0));
        if (!ok)
            return 0;
        // The shaders' worker (2026-10-06): every pass's shader compiled or read from the cache now, while the client
        // is at its login screen, not in the world's first frames (11 s of compiles, two frames of 5 and 7 s).
        // The cache is in WDB\comfyatmos (2026-10-06, the owner): WDB is the client's cache folder, and deleting it
        // costs only a background compile. The launcher's Clear the cache deletes *.wdb only, so it keeps these.
        // The cache was comfyatmos-cache (and comfyfog-cache before the rename) in the client folder: the first is
        // moved in, then both are deleted. When WDB cannot be made, the cache stays in comfyatmos-cache.
        wchar_t dir[MAX_PATH], oldDir[MAX_PATH];
        wcscpy_s(dir, g_iniPath);
        wchar_t* slash = wcsrchr(dir, L'\\') + 1;
        const size_t room = MAX_PATH - (slash - dir);
        wcscpy_s(oldDir, dir);
        wchar_t* oldSlash = oldDir + (slash - dir);
        wcscpy_s(slash, room, L"WDB");
        bool inWdb = CreateDirectoryW(dir, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
        if (inWdb)
        {
            wcscpy_s(slash, room, L"WDB\\comfyatmos");
            wcscpy_s(oldSlash, room, L"comfyatmos-cache");
            if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES && MoveFileW(oldDir, dir))
                Log("shaders: comfyatmos-cache moved to WDB\\comfyatmos");
            inWdb = CreateDirectoryW(dir, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
        }
        if (inWdb)
        {
            wcscpy_s(oldSlash, room, L"comfyatmos-cache");
            RemoveOldCache(oldDir);
            wcscpy_s(oldSlash, room, L"comfyfog-cache");
            RemoveOldCache(oldDir);
        }
        else
            wcscpy_s(slash, room, L"comfyatmos-cache");
        Log("shaders: the cache is %ls", slash);
        ShaderCacheStart(dir);
        return 0;
    }
}

// The spell layer's calls that go straight to the client's own device functions (spellabove.cpp).
HRESULT SpellAboveRawDrawPrim(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT startVertex, UINT primCount)
{
    return g_oDrawPrim(dev, prim, startVertex, primCount);
}

HRESULT SpellAboveRawDrawIdxPrim(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, INT baseVertex, UINT minIndex,
                                 UINT numVertices, UINT startIndex, UINT primCount)
{
    return g_oDrawIdxPrim(dev, prim, baseVertex, minIndex, numVertices, startIndex, primCount);
}

HRESULT SpellAboveRawDrawUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT primCount, const void* verts, UINT stride)
{
    return g_oDrawPrimUP(dev, prim, primCount, verts, stride);
}

HRESULT SpellAboveRawDrawIdxUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT minVertex, UINT numVertices,
                               UINT primCount, const void* indices, D3DFORMAT indexFmt, const void* verts, UINT stride)
{
    return g_oDrawIdxPrimUP(dev, prim, minVertex, numVertices, primCount, indices, indexFmt, verts, stride);
}

HRESULT SpellAboveRawSetRT(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* surface)
{
    return g_oSetRT(dev, index, surface);
}

HRESULT SpellAboveRawSetDS(IDirect3DDevice9* dev, IDirect3DSurface9* surface)
{
    return g_oSetDS(dev, surface);
}

HRESULT SpellAboveRawStretchRect(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* srcRect,
                                 IDirect3DSurface9* dst, const RECT* dstRect, D3DTEXTUREFILTERTYPE filter)
{
    return g_oStretchRect(dev, src, srcRect, dst, dstRect, filter);
}

// The fog's colour (2026-10-17, the owner: "set per the zone"): the light tables' fog band where you stand, for the
// zone and the hour, which is the colour the game fogs the open air with. It does not change with the view. In a
// building's room the game fogs the room with the building's own colour (MFOG; the Deeprun Tram's 1E3564), and the
// fog here keeps the zone's. Until the tables are read, the colour the world drew the most with (FogColourChoose).
bool WorldFogColor(DWORD& color)
{
    float rgb[3];
    if (LightsBand(7, rgb))
    {
        const auto q = [](float v) { return static_cast<DWORD>((std::min)((std::max)(v, 0.0f), 1.0f) * 255.0f + 0.5f); };
        color = 0xFF000000 | (q(rgb[0]) << 16) | (q(rgb[1]) << 8) | q(rgb[2]);
        return true;
    }
    if (!g_haveWorldFogColor)
        return false;
    color = g_worldFogColor;
    return true;
}

// /atmos probe: the same as F12, which a key sent to the game sometimes misses.
void ProbeArm()
{
    g_probe.armed = true;
    ProbeClipStart();
    ReportStart("/atmos probe");
    g_orderArm = true;
}

// /atmos bench: the same as Alt+F12. A second one while it runs stops it, as the key does.
void BenchArm()
{
    g_benchArmed = true;
}

// The fog the client has set now (2026-10-16): at the water's first draw, the fog it set for its own water, which
// our water replaces. WorldFog is the start in effect at the world's last fog end, and the client sets other fog for
// other draws (start 0 or 95 yards in Stormwind, the end the same): which came last changed with a small turn of the
// camera, and the water's fog with it, lighter or darker (the owner).
bool CurrentFog(float& start, float& end)
{
    if (!g_fog.haveStart || !g_fog.haveEnd || g_worldEnded)
        return false;
    start = D2F(g_fog.start);
    end = D2F(g_fog.end);
    return end > 2.0f;
}

bool WorldFog(float& start, float& end)
{
    if (!g_haveWorldFog)
        return false;
    start = D2F(g_worldFogStart);
    end = D2F(g_worldFogEnd);
    return true;
}

// The hot reload's detach, called by comfyhot.dll on its own thread (see HotDetach). 1 when this copy has let go,
// 0 when the game drew no frame within timeoutMs: then it has not, and the old copy keeps running.
extern "C" __declspec(dllexport) int ComfyHotDetach(DWORD timeoutMs)
{
    const double t0 = Now();
    while (g_attaching && (Now() - t0) * 1000.0 < timeoutMs)
        Sleep(10);
    if (g_attaching)
        return 0;
    if (g_patched.empty())
    {
        Log("hot reload: detached (nothing was patched)");
        return 1;
    }
    if (!g_oPresent)
    {
        // Present was never hooked, so no frame comes through here: the slots are given back from this thread.
        const int restored = RestoreSlots();
        Log("hot reload: detached without a frame, %d slots given back", restored);
        return 1;
    }
    InterlockedExchange(&g_hotState, 1);
    const DWORD left = static_cast<DWORD>((std::max)(0.0, timeoutMs - (Now() - t0) * 1000.0));
    if (WaitForSingleObject(g_hotDone, left) == WAIT_OBJECT_0)
        return 1;
    if (InterlockedCompareExchange(&g_hotState, 0, 1) == 1)
    {
        Log("hot reload: no frame within %lu ms, so this copy stays", timeoutMs);
        return 0;
    }
    WaitForSingleObject(g_hotDone, INFINITE);   // the frame took it just now
    return 1;
}

BOOL APIENTRY DllMain(HMODULE self, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        InitializeCriticalSection(&g_lock);
        g_lockReady = true;
        DisableThreadLibraryCalls(self);

        // Our hooks are function pointers in DXVK's vtable; unloading this image would leave them dangling.
        HMODULE pin = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           reinterpret_cast<LPCWSTR>(&g_lock), &pin);
        const bool oldIni = ResolveIniPath(self, g_iniPath, MAX_PATH);
        // The log goes in the client's Logs folder, with the game's own chat and combat logs (2026-10-06, the
        // owner); the client folder holds it only when Logs cannot be made. One left in the client folder by an
        // older version is deleted, so nothing reads it as this run's.
        wcscpy_s(g_logPath, g_iniPath);
        wchar_t* logName = wcsrchr(g_logPath, L'\\') + 1;
        wcscpy_s(logName, MAX_PATH - (logName - g_logPath), L"comfyatmos.log");
        DeleteFileW(g_logPath);
        wcscpy_s(logName, MAX_PATH - (logName - g_logPath), L"Logs");
        if (CreateDirectoryW(g_logPath, nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)
            wcscpy_s(logName, MAX_PATH - (logName - g_logPath), L"Logs\\comfyatmos.log");
        else
            wcscpy_s(logName, MAX_PATH - (logName - g_logPath), L"comfyatmos.log");
        DeleteFileW(g_logPath);
        // A copy loaded by the hot reload: what /atmos set in the last copy, laid over the ini as it was there.
        const std::string handed = HotTake("comfyatmos.overrides");
        for (size_t at = 0; at < handed.size();)
        {
            size_t end = handed.find('\n', at);
            if (end == std::string::npos)
                end = handed.size();
            const std::string line = handed.substr(at, end - at);
            const size_t eq = line.find('=');
            if (eq != std::string::npos)
                ConfigOverrides()[line.substr(0, eq)] = line.substr(eq + 1);
            at = end + 1;
        }
        LoadSettings(g_iniPath);
        CVarsAfterLoad();
        TimeReload();
        const std::string time = HotTake("comfyatmos.time");
        if (!time.empty())
        {
            TimeTakeOver(time);
            Log("hot reload: %u /atmos values and the time (%s) from the last copy",
                static_cast<unsigned>(ConfigOverrides().size()), time.c_str());
        }
        Log("comfyatmos loaded (module=%p, effects %s)", self, g_cfg.master ? "on" : "off");
        if (oldIni)
            Log("comfyatmos.ini is not there, so comfyfog.ini is read (the old name, until v0.10.0-alpha). Rename it "
                "comfyatmos.ini.");

        g_hotDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (g_cfg.hook)
        {
            g_attaching = 1;
            HANDLE t = CreateThread(nullptr, 0, AttachThread, nullptr, 0, nullptr);
            if (t)
                CloseHandle(t);
            else
            {
                g_attaching = 0;
                Log("FATAL: could not start the attach thread");
            }
        }
        else
        {
            Log("hook = 0, so nothing is patched: comfyatmos is inert this run");
        }
    }
    return TRUE;
}
