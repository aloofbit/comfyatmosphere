// spelllight: 3D lights for spell effects (v8: all 15 approved spells, in-game switch, night only).
//
// The client draws a spell effect as ordinary additive world draws: fixed-function particles and ribbons
// (a texture from spelltex.cpp's table), and M2 spell views (a model from spellgeo.cpp's table, drawn with
// a vertex shader). This file watches the world's additive draws in the draw hooks (comfyatmos.cpp,
// SpellLightNoteDraw), recognises the effects of a table of rules by texture name, texture fingerprint or
// model geometry, reads a few of the draw's vertices and turns them into world positions (lamps.cpp's
// LampDrawPoints, the same transform the lamp tracker uses), and keeps one live light per spell and part:
//
//   hand      the caster's hand during the cast (the precast / cast hand particles or model): one light
//   missile   the flying projectile: one light, following its centre (or the trail's leading end) frame by frame
//   beam      a channel beam between caster and target: the two farthest vertices are its ends, and
//             SpellLightGather places several lights along the segment between them
//
// v1..v7 (2026-12-30/31) built and tested this on Shadow Bolt (#6) and Drain Life (#23): the log-driven
// rules for this client's HD effects (texture fingerprints outside spelltex's table, view-space ribbons,
// whole trail ribbons read with kMaxPts 256, the bolt's own kCore draw fixing the missile light's place,
// one tenth brightness for the beam's several lights and the same strength for hand and missile).
//
// v8 (2026-12-31): every approved spell, the options switch and the night gate.
//   - kSpells now holds all 15 approved spells with the owner's colours (hex main / core highlight):
//       1 Fireball #FF5A14/#FFD070   2 Frostbolt #66CCFF/#E0F6FF   3 Pyroblast #FF4A0A/#FFE08A
//       4 Arcane Missiles #B45CFF/#F2DCFF   6 Shadow Bolt #8A3CFF/#D6BCFF   8 Soul Fire #FF3C00/#FFE8A0
//      10 Death Coil #8A3CFF/#D6BCFF   14 Wrath #7EE04A/#EAFFD0   17 Lightning Bolt #7FC8FF/#F0FAFF
//      23 Drain Life #5CFF6E/#D8FFE0   24 Drain Mana #4FA8FF/#DCF0FF   25 Drain Soul #9B4DFF/#E6D4FF
//      26 Health Funnel #FF4040/#FFB0A0   27 Mind Flay #8A3CFF/#D6BCFF   18 Chain Lightning #7FC8FF/#F0FAFF
//   - rules: the hand models of spellgeo.cpp's table (ice_precast_low_hand / ice_cast_low_hand, magic_
//     precast_hand / magic_cast_hand, wrath_precast_hand, lightning_precast_low_hand / lightning_cast_hand),
//     the fire hand's particle textures (Fire_Precast_Hand.m2 and Fire_Cast_Hand.m2 have no mesh, only
//     emitters: flamelicksmall, genericglow2b, flare, lensflare1, shockwavewater1, yellow_glow,
//     yellow_glow3, only within kTightRadius yards), the missile models of the table (fireball_missile_*,
//     firebolt_missile_low, frostbolt, ice_missile_*, pyroblast_missile, arcane_missile*, deathcoil_missile,
//     wrath_missile, lightningbolt_missile, lightningboltivus_missile), and the channel beams by the
//     top-mip fingerprint of their SpellChainEffects textures (ManaBeam, DrainManaLightning, Beam_Red,
//     Beam_Purple, Lightning, ShockLightning; SoulBeam was already Drain Life's).
//   - three rule flags take the spell from the spell the player is casting / channeling (the addon writes
//     its name into comfyCast, cvars.cpp logs it and CVarsCastName() returns it): fire hand textures pick
//     Fireball / Pyroblast / Soul Fire; shockwave10 picks Shadow Bolt / Frostbolt; SoulBeam picks Drain
//     Life / Drain Soul. Without a cast name they fall back to Fireball / Shadow Bolt / Drain Life.
//   - the switch: the "技能光照" checkbox in the options' 灯光 page (comfySpellLight, cvars.cpp) is
//     [spelllight] enabled. Off: every entry point returns at once, exactly as without this file.
//   - night only: every entry point is gated by NightOn() = NightWeight(ClientHour()) > 0 (sun.h): 0 by
//     day, rising at [night] dusk and falling at dawn. By day SpellLightActive() is false (lampglow.cpp
//     does nothing for spells), SpellLightGather adds no light, and the draw hook returns at once, so the
//     game is exactly as without this file. The light also scales by the night weight at the edges.
//
// Each light fades in quickly and lingers a moment after its draw stops (so a gap of a frame or two between
// draws does not make it blink). lampglow.cpp gathers them into its light list (LampLight kind 2) with the
// spell's own colours: a glow colour for the air and a surface colour for the ground and bodies near it.
// They are not scaled by the lamp dials.
//
// The colours are the table the owner approved (hex, main glow / core highlight); the hand particles'
// textures are dark, so the colour comes from the table, never from the texture.
//
// v9 (2026-12-31): fixes from the v8 test, and every rule of the 15 spells checked:
//   - geometry matching never hit in the v8 test ("vb 8501 geo hits 0"): spellabove.cpp's GeoOfVB locked
//     the whole buffer with D3DLOCK_NOSYSLOCK and the lock failed on every model. v9 locks the exact
//     range with plain D3DLOCK_READONLY (lamps.cpp's working call), so the model rules (all 15 spells'
//     hands and missiles, Death Coil's missile, Drain Life's model) hit again, and the draw log carries
//     the vertex-buffer hash (vbh=) and the 30 s line the lock failures.
//   - v8's ribbonne1 rule (Drain Life beam) matched the EarthElementalTotem's ribbonne1 ribbon: 8 green
//     lights at the camera, a full-screen green flash when a totem was placed. Removed; the totem's
//     green_glow2 / green_glow3 are kept out of Wrath's rules by their 116-vertex buffer count.
//   - the shared-effect rules now require the cast they belong to (kCastFire: Fireball / Pyroblast /
//     Soul Fire; kCastShadow: Shadow Bolt / Frostbolt; kCastDrain: Drain Life / Drain Soul; kCastArcane:
//     Arcane Missiles; kCastFrost: Frostbolt) instead of falling back to Shadow Bolt / Drain Life, so a
//     Frostbolt's Shockwave10 hand layer no longer flashed Shadow Bolt's purple and a Drain Soul channel
//     is no longer Drain Life's green. The cast name is remembered for 2.5 s after the client clears it
//     (release swirls, flying missiles, channel events) and the addon keeps it through a channel.
//   - texture + vertex-buffer-count fallbacks for every hand and missile whose model file may differ
//     from the geometry table (fire 43/51/27, frostbolt 187 and ice hand 16, arcane 8/16 and 27/54/81/
//     108, wrath 116, lightning 116/108/20); the fire hand textures and the beam rules only fire while
//     their spell is cast and beams must start near the player (kNearBeam).
//
// v10 (2026-12-31): fixes from the v9 test (all 15 spells, night, 144 fps, no lock failures):
//   - channels: this client's channel bar text is the generic "正在引导" (not the spell name), so the addon
//     now sends the class instead ("channel:warlock", or the spell's own name when the class has only one
//     channel: a priest's Mind Flay, a mage's Arcane Missiles, a friendly target's Health Funnel). The DLL
//     tells a warlock's channels apart by the beam's texture: SoulBeam (0x3AEF) Drain Life, or Health Funnel
//     when the addon named it (a pet target); Beam_Purple (0xA3F1) Drain Soul; ManaBeam / DrainManaLightning
//     Drain Mana; Beam_Red (0x954C) Health Funnel. v9 rejected Drain Life and Health Funnel outright (cast
//     name "正在引导") and labelled Drain Soul's Beam_Purple as Mind Flay.
//   - Fireball's missile: this client's HD missile models (patch-P, 43 vertices) are drawn additively only
//     as their particle emitters (t_vfx_fire_anim02_64, breath24, lavalump2), away from the hand; the mesh
//     itself never reaches the additive hook. New rules take those textures while a fire spell is cast, as
//     hand within kHandRadius yards and missile beyond. The same textures are drawn by every brazier and
//     campfire, so a fire particle that keeps being drawn at the same spot for kStaticAfter seconds is
//     dropped as a static world fire (kFireTrail).
//   - Shadow Bolt's purple_glow2 rule matched every purple glow in the world (v9 test: 17 000 matches per
//     30 s at 90-100 yards in a city, a Shadow Bolt missile light on other players' effects): it now needs
//     a Shadow Bolt / Frostbolt cast (kCastShadow) and no missile light is placed beyond kMissileRadius.
//   - diagnostics: the draw line carries the draw's distance from the player (probed once per new
//     signature), a rejected candidate names the flag that rejected it, each change of the resolved cast
//     state is logged ("cast state -> Fireball (comfyCast '火球术')"), and the night state is logged at
//     start too.
//
// v11 (2026-12-31): the owner's report: turning 技能光照 on drops the frame rate although nobody casts.
//   The client makes ~700-1400 draw calls a frame (2.8-3.1 million per 30 s in a city, 260-470 thousand of
//   them additive) and the hook was called for every one of them: NightOn() (the client clock read and the
//   night weight) and GetRenderState on each draw, the full texture / vertex-buffer / rule inspection on
//   each additive draw. Now the hook does one branch per draw and watches only while the player is casting
//   or channeling a spell it knows (comfyCast, with the kCastGrace after the client clears it) or a light is
//   still alive: the cast state, the night weight and the live-light test are taken once a frame in
//   SpellLightFrameBegin (g_watch). Idle with the switch on the game is as without this file; during a cast
//   the inspection runs as before. With it, other units' spell effects no longer light up on their own (the
//   owner's "no false lights": other players' purple glows); the player's own cast, its release swirls and
//   the flying missile (within the grace) still do. Also, while logging is off, the two render states that
//   only the draw log names (SRCBLEND, ZWRITEENABLE) are no longer queried.
//
// v12 (2026-12-31): only the player's own cast lights up; other units' spell effects never light up,
//   whether or not the player is casting. Every rule's spell must be the player's cast state (OwnCastOk /
//   RuleSpell), and the draw hook's gate (g_watch) only opens while the player casts or channels a known
//   spell or a light is still alive, so another unit's spell draws are never inspected (no option for it:
//   the earlier "屏蔽他人技能" checkbox was removed at the owner's request).
//
// v13 (2026-12-31): the fireball missile light stuck on the target. The HD fireball's impact burst at the
//   target draws the same fire particles (kFireTrail) as the flying missile; it expands and lingers for a
//   second or two, so the old per-spot static filter never dropped it: the missile light stayed on the
//   target and the next cast's missile shared its slot, the light splitting from the missile. Now a
//   kFireTrail missile slot follows the frame's mean fire position (Live fx/fy/fz): while the missile
//   flies that mean moves; when it stays within kStillRadius for kStillAfter seconds the fire is a
//   lingering one (the impact burst), the spot becomes a linger spot (kLingerRadius, kLingerLife) and
//   every fire draw near it is dropped (counted in static drops), so the light fades out at the impact
//   and the next missile's draws, away from the spot, start a new flight. Also the 0.5 s match log
//   names the draw's texture.
//
// v14 (2026-12-31): the warlock's drain beams all showed the first cast's colour. This client draws Drain
//   Life and Drain Soul with the same beam texture (SoulBeam, hash 0x3AEF) and tints it per spell in the
//   draw (the vertex colour and/or D3DRS_TEXTUREFACTOR); the addon only sends "channel:warlock" for both.
//   The rule resolved every warlock channel to Drain Life (green). Now DrawTint reads the draw's tint and
//   a SoulBeam draw during a warlock channel takes its spell from the hue: green = Drain Life, purple
//   (blue over green, red over green) = Drain Soul, blue (blue over green, green over red) = Drain Mana,
//   red = Health Funnel; the tint is logged with the draw log. A Beam_Purple draw during a warlock
//   channel takes the same tint-chosen drain (Drain Soul in the table).
//   The test log showed the beam's FVF is XYZ|NORMAL|TEX1 (no vertex colour), the texture factor white
//   and stage 0 = texture x current: the colour is the fixed-function material (D3DRS_LIGHTING with
//   D3DMATERIAL9 diffuse/emissive), which DrawTint now reads too (and the log names the lighting state,
//   material, stage 1 state and stage 1 texture).
//
// v15 (2026-12-31): the v14 test log showed the beam draw itself is identical for every drain (white
//   material, white texture factor, no vertex colour, stage 0 texture x current): the colour is the
//   picture in the beam texture (SoulBeam is green, Beam_Purple is purple). This client keeps one
//   texture object for the beam pictures of the same size and format (both 256x64 DXT1) and writes the
//   new picture into it; the spelltex cache keyed on the object kept the first picture's fingerprint,
//   so the first drain cast decided every later drain's rule (and its light colour). NoteDraw now
//   re-hashes a 256x64 DXT1 texture (SpellTexRecheck, 0.25 s per object) before the rules read its
//   fingerprint, and a Beam_Purple draw during a warlock channel is always Drain Soul (kPurpleBeam).
//
// [spelllight] enabled = 0 (or the checkbox off) leaves the game exactly as without this file.

#define CINTERFACE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <d3d9.h>

#include "client.h"
#include "common.h"
#include "config.h"
#include "cvars.h"
#include "lamps.h"
#include "spellabove.h"
#include "spellgeo.h"
#include "spelltex.h"
#include "spelllight.h"
#include "sun.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    enum Role { kHand = 0, kMissile = 1, kBeam = 2 };

    // The 15 approved spells, in the order of the owner's numbered table.
    enum SpellId
    {
        kFireball = 0, kFrostbolt, kPyroblast, kArcaneMissiles, kShadowBolt, kSoulFire, kDeathCoil, kWrath,
        kLightningBolt, kDrainLife, kDrainMana, kDrainSoul, kHealthFunnel, kMindFlay, kChainLightning,
        kSpellCount
    };

    // v10: the cast state when the addon cannot name the channeled spell (this client's channel bar text is
    // the generic "正在引导"): the addon sends the class instead. kChannelWarlock: the warlock's drains and
    // Health Funnel, told apart by the beam's texture; kChannelOther: another class's channel (no rule fires).
    constexpr int kChannelWarlock = 100;
    constexpr int kChannelOther   = 101;

    struct SpellDef
    {
        const char* name;
        float       main[3];   // the glow in the air
        float       core[3];   // the hot core highlight
    };
    const SpellDef kSpells[kSpellCount] = {
        // 1 Fireball: #FF5A14 / #FFD070
        { "Fireball",        { 1.000f, 0.353f, 0.078f }, { 1.000f, 0.816f, 0.439f } },
        // 2 Frostbolt: #66CCFF / #E0F6FF
        { "Frostbolt",       { 0.400f, 0.800f, 1.000f }, { 0.878f, 0.965f, 1.000f } },
        // 3 Pyroblast: #FF4A0A / #FFE08A
        { "Pyroblast",       { 1.000f, 0.290f, 0.039f }, { 1.000f, 0.878f, 0.541f } },
        // 4 Arcane Missiles: #B45CFF / #F2DCFF
        { "Arcane Missiles", { 0.706f, 0.361f, 1.000f }, { 0.949f, 0.863f, 1.000f } },
        // 6 Shadow Bolt: #8A3CFF / #D6BCFF
        { "Shadow Bolt",     { 0.541f, 0.235f, 1.000f }, { 0.839f, 0.737f, 1.000f } },
        // 8 Soul Fire: #FF3C00 / #FFE8A0
        { "Soul Fire",       { 1.000f, 0.235f, 0.000f }, { 1.000f, 0.910f, 0.627f } },
        // 10 Death Coil: #8A3CFF / #D6BCFF
        { "Death Coil",      { 0.541f, 0.235f, 1.000f }, { 0.839f, 0.737f, 1.000f } },
        // 14 Wrath: #7EE04A / #EAFFD0
        { "Wrath",           { 0.494f, 0.878f, 0.290f }, { 0.918f, 1.000f, 0.816f } },
        // 17 Lightning Bolt: #7FC8FF / #F0FAFF
        { "Lightning Bolt",  { 0.498f, 0.784f, 1.000f }, { 0.941f, 0.980f, 1.000f } },
        // 23 Drain Life: #5CFF6E / #D8FFE0
        { "Drain Life",      { 0.361f, 1.000f, 0.431f }, { 0.847f, 1.000f, 0.878f } },
        // 24 Drain Mana: #4FA8FF / #DCF0FF
        { "Drain Mana",      { 0.310f, 0.659f, 1.000f }, { 0.863f, 0.941f, 1.000f } },
        // 25 Drain Soul: #9B4DFF / #E6D4FF
        { "Drain Soul",      { 0.608f, 0.302f, 1.000f }, { 0.902f, 0.831f, 1.000f } },
        // 26 Health Funnel: #FF4040 / #FFB0A0
        { "Health Funnel",   { 1.000f, 0.251f, 0.251f }, { 1.000f, 0.690f, 0.627f } },
        // 27 Mind Flay: #8A3CFF / #D6BCFF
        { "Mind Flay",       { 0.541f, 0.235f, 1.000f }, { 0.839f, 0.737f, 1.000f } },
        // 18 Chain Lightning: #7FC8FF / #F0FAFF
        { "Chain Lightning", { 0.498f, 0.784f, 1.000f }, { 0.941f, 0.980f, 1.000f } },
    };

    // Rule flags.
    constexpr unsigned kNearPlayer   = 1;    // the draw's centre must be within kHandRadius yards of the player
    constexpr unsigned kRoleByPlayer = 4;    // hand while its centre is near the player, missile once it is away
    constexpr unsigned kCore         = 8;    // the bolt itself: when one is drawn in a frame it fixes the missile light's place
    constexpr unsigned kHandTight    = 16;   // a hand particle texture other effects share: only within kTightRadius yards
    constexpr unsigned kCastFire     = 32;   // fire hand: the casting spell picks Fireball / Pyroblast / Soul Fire
    constexpr unsigned kCastShadow   = 64;   // shockwave10 hand: the casting spell picks Shadow Bolt / Frostbolt
    constexpr unsigned kCastDrain    = 128;  // SoulBeam: Drain Life, Drain Soul, Health Funnel; a warlock channel
    constexpr unsigned kCastArcane   = 256;  // v9: only while Arcane Missiles is channeled
    constexpr unsigned kCastFrost    = 512;  // v9: only while / just after Frostbolt
    constexpr unsigned kFixed        = 1024; // v9: fixed-function draws only (no vertex buffer): the 0-vertex shadow hand
    constexpr unsigned kNearBeam     = 2048; // v9: a beam must have a vertex within kBeamNearRadius yards of the player
    // v10: the channel beams, resolved by texture (a warlock channel is "channel:warlock", not a spell name).
    constexpr unsigned kPurpleBeam   = 4096; // 0xA3F1 Beam_Purple: Drain Soul (warlock channel) or Mind Flay (priest)
    constexpr unsigned kManaBeam     = 8192; // ManaBeam / DrainManaLightning: Drain Mana (warlock channel)
    constexpr unsigned kRedBeam      = 16384; // Beam_Red: Health Funnel (warlock channel)
    constexpr unsigned kDrainGlow    = 32768; // 0x20EE glow: Drain Life / Drain Soul (warlock channel)
    constexpr unsigned kFireTrail    = 65536; // fire missile particles: a spot that stays put is a brazier
    constexpr float    kHandRadius   = 3.0f;
    constexpr float    kTightRadius  = 2.0f;
    constexpr float    kBeamNearRadius = 8.0f;
    constexpr float    kMissileRadius = 50.0f;  // v10: a missile-role light farther than this is not the player's
    constexpr double   kStaticAfter  = 0.40;    // v10: seconds a fire particle must stay at one spot to be a brazier
    // v13: a fire-trail missile light that stays put is a lingering fire (the fireball's impact burst).
    constexpr double   kStillAfter   = 0.22;    // seconds its mean must stay within kStillRadius to be one
    constexpr float    kStillRadius  = 2.0f;    // yards
    constexpr float    kLingerRadius = 6.0f;    // yards around a lingering fire whose fire draws are dropped
    constexpr double   kLingerLife   = 0.50;    // seconds a linger spot lives without a fire draw near it
    constexpr float    kStaticRadius = 1.0f;    // v10: yards around that spot
    constexpr int      kMaxStatic    = 8;       // v10: spots remembered per light

    // One recognition rule: a spell model by its geometry name (spellgeo.cpp), or a texture by its name
    // (spelltex.cpp), or a texture outside that table by its top-mip fingerprint hash (SpellTexFingerprint):
    // the owner's client draws its own HD spell textures, which are not in the table. Optionally only at a
    // vertex count (v0, or v0/v1: a draw or its vertex buffer) and, for a model, only from a vertex buffer of
    // vbv vertices (the client's 98-vertex missile is deathcoil_missile.m2's vertex count, but its vertex
    // data hashes differently from the table's).
    struct Rule
    {
        int          spell;
        int          role;
        const char*  geo;
        const char*  tex;
        unsigned long long hash;
        unsigned     v0, v1;
        unsigned     vbv;
        unsigned     flags;
        int          geoIdx = -2;   // resolved from the tables on first use: -2 unset, -1 absent
        int          texIdx = -2;
        unsigned     vbv2 = 0, vbv3 = 0, vbv4 = 0;   // v9: more accepted vertex-buffer counts
    };
    Rule kRules[] = {
        // --- 1 Fireball ---
        // Fire_Precast_Hand.m2 / Fire_Cast_Hand.m2 have no mesh: only emitters with these textures. Other
        // effects share them (fire totems, flares), so only within kTightRadius yards AND only while a fire
        // spell is being cast (v9: v8 matched a flare 1.5 yd away at any time).
        { kFireball, kHand, nullptr, "flamelicksmall", 0ULL, 0, 0, 0, kHandTight | kCastFire },
        { kFireball, kHand, nullptr, "genericglow2b", 0ULL, 0, 0, 0, kHandTight | kCastFire },
        { kFireball, kHand, nullptr, "flare", 0ULL, 0, 0, 0, kHandTight | kCastFire },
        { kFireball, kHand, nullptr, "lensflare1", 0ULL, 0, 0, 0, kHandTight | kCastFire },
        { kFireball, kHand, nullptr, "shockwavewater1", 0ULL, 0, 0, 0, kHandTight | kCastFire },
        { kFireball, kHand, nullptr, "yellow_glow", 0ULL, 0, 0, 0, kHandTight | kCastFire },
        { kFireball, kHand, nullptr, "yellow_glow3", 0ULL, 0, 0, 0, kHandTight | kCastFire },
        // Missiles by model geometry (spellgeo.cpp); kCastFire gives the fire spell's own colour.
        { kFireball, kMissile, "fireball_missile_low.m2", nullptr, 0ULL, 0, 0, 0, kCore | kCastFire },
        { kFireball, kMissile, "fireball_missile_high.m2", nullptr, 0ULL, 0, 0, 0, kCore | kCastFire },
        { kFireball, kMissile, "firebolt_missile_low.m2", nullptr, 0ULL, 0, 0, 0, kCore | kCastFire },
        // v9 fallback when the client's file is not the geometry table's: the fire missile mesh draws
        // (vertex buffers of 43 = patch-P, 51 = model.MPQ, 27 = firebolt) with their own textures.
        { kFireball, kMissile, nullptr, "ribbonne1_red2", 0ULL, 0, 0, 43, kCore | kCastFire, -2, -2, 51 },
        { kFireball, kMissile, nullptr, "moltenrock", 0ULL, 0, 0, 43, kCore | kCastFire, -2, -2, 51, 27 },
        { kFireball, kMissile, nullptr, "red_glow3", 0ULL, 0, 0, 43, kCore | kCastFire, -2, -2, 51, 27 },
        { kFireball, kMissile, nullptr, "clouds8x8", 0ULL, 0, 0, 43, kCore | kCastFire, -2, -2, 51, 27 },
        { kFireball, kMissile, nullptr, "lavalump2", 0ULL, 0, 0, 43, kCore | kCastFire, -2, -2, 51, 27 },
        { kFireball, kMissile, nullptr, "lensflare1", 0ULL, 0, 0, 43, kCore | kCastFire, -2, -2, 51 },
        // v10: the HD fireball / pyroblast missile (patch-P models, 43 vertices: MOLTENROCK, BREATH24,
        // T_VFX_FIRE_ANIM02_64, RED_GLOW3) is drawn additively only as particles, away from the hand (its
        // mesh never reaches the additive hook). Near the hand they are the hand's glow, away the missile;
        // every brazier and campfire draws them too, so kFireTrail drops a spot that stays put.
        { kFireball, kHand, nullptr, "t_vfx_fire_anim02_64", 0ULL, 0, 0, 0, kRoleByPlayer | kCastFire | kFireTrail },
        { kFireball, kHand, nullptr, "breath24", 0ULL, 0, 0, 0, kRoleByPlayer | kCastFire | kFireTrail },
        { kFireball, kHand, nullptr, "lavalump2", 0ULL, 0, 0, 0, kRoleByPlayer | kCastFire | kFireTrail },
        // --- 2 Frostbolt ---
        { kFrostbolt, kHand, "ice_precast_low_hand.m2", nullptr, 0ULL, 0, 0, 0, kNearPlayer },
        { kFrostbolt, kHand, "ice_cast_low_hand.m2", nullptr, 0ULL, 0, 0, 0, kNearPlayer },
        { kFrostbolt, kMissile, "frostbolt.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kFrostbolt, kMissile, "ice_missile_low.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kFrostbolt, kMissile, "ice_missile_med.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kFrostbolt, kMissile, "ice_missile_high.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kFrostbolt, kMissile, "ice_missile_uber.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        // v9 fallback: frostbolt.m2's mesh draw (187-vertex buffer, blue_glow2) and the 16-vertex ice hand
        // model's blue_glow2 layer at the hand while Frostbolt is cast.
        { kFrostbolt, kMissile, nullptr, "blue_glow2", 0ULL, 0, 0, 187, kCore },
        { kFrostbolt, kHand, nullptr, "blue_glow2", 0ULL, 0, 0, 16, kNearPlayer | kCastFrost },
        // --- 3 Pyroblast ---
        { kPyroblast, kMissile, "pyroblast_missile.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        // v9 fallback: pyroblast_missile.m2's mesh (43/51-vertex buffer, shockwave4white).
        { kPyroblast, kMissile, nullptr, "shockwave4white", 0ULL, 0, 0, 43, kCore | kCastFire, -2, -2, 51 },
        // --- 4 Arcane Missiles ---
        { kArcaneMissiles, kHand, "magic_precast_hand.m2", nullptr, 0ULL, 0, 0, 0, kNearPlayer },
        { kArcaneMissiles, kHand, "magic_cast_hand.m2", nullptr, 0ULL, 0, 0, 0, kNearPlayer },
        { kArcaneMissiles, kMissile, "arcane_missile.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kArcaneMissiles, kMissile, "arcane_missile_lvl1.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kArcaneMissiles, kMissile, "arcane_missile_lvl2.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kArcaneMissiles, kMissile, "arcane_missile_lvl3.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kArcaneMissiles, kMissile, "arcane_missile_lvl4.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        // v9 fallback: the arcane hand models (8 / 16-vertex buffers, cyan_glow3) at the hand, and the
        // arcane missile mesh (27/54/81/108-vertex buffers, ribbonblur1bea_purple), only while the channel
        // runs (kCastArcane: Enchant / Disenchant use cyan_glow3 on 8-vertex hands too).
        { kArcaneMissiles, kHand, nullptr, "cyan_glow3", 0ULL, 0, 0, 8, kNearPlayer | kCastArcane, -2, -2, 16 },
        { kArcaneMissiles, kMissile, nullptr, "ribbonblur1bea_purple", 0ULL, 0, 0, 27, kCore | kCastArcane, -2, -2, 54, 81, 108 },
        // --- 6 Shadow Bolt (v2..v7; v9: stricter flags) ---
        { kShadowBolt, kHand, nullptr, "fire1a2", 0ULL, 0, 0, 0, kNearPlayer },
        { kShadowBolt, kHand, nullptr, "purple_glow2", 0ULL, 0, 0, 0, kRoleByPlayer | kFixed | kCastShadow },
        { kShadowBolt, kHand, nullptr, nullptr, 0xFB4560F306F62CA1ULL, 0, 0, 48, kRoleByPlayer | kCore },
        // v9: the 0-vertex Shadow_Precast_Low_Hand particles (fixed-function Shockwave10). Ice_Precast_Low_Hand
        // lists Shockwave10 too, so only while a Shadow Bolt / Frostbolt is cast and never a vertex-buffer draw.
        { kShadowBolt, kHand, nullptr, "shockwave10", 0ULL, 4, 8, 0, kNearPlayer | kCastShadow | kFixed },
        // --- 8 Soul Fire --- (fire hand and fire missiles above; kCastFire picks Soul Fire)
        // --- 10 Death Coil ---
        { kDeathCoil, kMissile, "deathcoil_missile.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        // --- 14 Wrath ---
        { kWrath, kHand, "wrath_precast_hand.m2", nullptr, 0ULL, 0, 0, 0, kNearPlayer },
        { kWrath, kMissile, "wrath_missile.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        // v9 fallback: wrath_precast_hand / wrath_missile are 116-vertex buffers. The 267-vertex
        // EarthElementalTotem also draws green_glow2 / green_glow3 / ribbonne1: the 116 filter keeps it out
        // (v8's ribbonne1 rule lit the whole screen green when a totem was placed).
        { kWrath, kHand, nullptr, "green_glow2", 0ULL, 0, 0, 116, kNearPlayer },
        { kWrath, kHand, nullptr, "lightningball_green", 0ULL, 0, 0, 116, kNearPlayer },
        { kWrath, kHand, nullptr, "lightning_green", 0ULL, 0, 0, 116, kNearPlayer },
        { kWrath, kMissile, nullptr, "green_glow3", 0ULL, 0, 0, 116, kCore },
        { kWrath, kMissile, nullptr, "lightning_green", 0ULL, 0, 0, 116, kCore },
        // --- 17 Lightning Bolt (and Chain Lightning's hand, the same blue) ---
        { kLightningBolt, kHand, "lightning_precast_low_hand.m2", nullptr, 0ULL, 0, 0, 0, kNearPlayer },
        { kLightningBolt, kHand, "lightning_cast_hand.m2", nullptr, 0ULL, 0, 0, 0, kNearPlayer },
        { kLightningBolt, kMissile, "lightningbolt_missile.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        { kLightningBolt, kMissile, "lightningboltivus_missile.m2", nullptr, 0ULL, 0, 0, 0, kCore },
        // v9 fallback: the lightning hand (108 patch-P / 116 model.MPQ / 20 cast-hand buffers) at the hand,
        // and the 116-vertex lightning missile away from the player.
        { kLightningBolt, kHand, nullptr, "zap1b", 0ULL, 0, 0, 116, kNearPlayer, -2, -2, 108, 20 },
        { kLightningBolt, kHand, nullptr, "lightningball", 0ULL, 0, 0, 116, kNearPlayer, -2, -2, 108, 20 },
        { kLightningBolt, kMissile, nullptr, "zap1b", 0ULL, 0, 0, 116, kCore },
        { kLightningBolt, kMissile, nullptr, "lightningball", 0ULL, 0, 0, 116, kCore },
        { kLightningBolt, kMissile, nullptr, "zap1", 0ULL, 0, 0, 116, kCore },
        // --- 23 Drain Life (v2..v7; v9: ribbonne1 removed, kCastDrain strict; v10: warlock channel) ---
        { kDrainLife, kBeam, "lifedrain_missile.m2", nullptr, 0ULL, 0, 0, 0, 0 },
        // v9: ribbonne1 (a generic green ribbon the EarthElementalTotem draws too) is gone: v8 matched a
        // totem's ribbonne1 as a Drain Life beam and put 8 green lights at the camera (full-screen flash).
        // This client's Drain Life is the SoulBeam fingerprint below.
        // v10: SoulBeam is Drain Life during a warlock channel, Health Funnel when the addon named it
        // (a pet target), Drain Soul when that was named.
        { kDrainLife, kBeam, nullptr, nullptr, 0x3AEF433097B394B8ULL, 0, 0, 0, kCastDrain | kNearBeam },
        // v10: the 0x20EE glow: Drain Life / Drain Soul while a warlock channels (kDrainGlow).
        { kDrainLife, kBeam, nullptr, nullptr, 0x20EE1B0B3E52CB9DULL, 0, 0, 0, kDrainGlow },
        // --- 24 Drain Mana ---
        { kDrainMana, kBeam, nullptr, nullptr, 0xBE10870E871F2BDAULL, 0, 0, 0, kManaBeam | kNearBeam },
        { kDrainMana, kBeam, nullptr, nullptr, 0x42ABCEA981196C8AULL, 0, 0, 0, kManaBeam | kNearBeam },
        // --- 25 Drain Soul ---
        // v10: Beam_Purple is Drain Soul during a warlock channel, Mind Flay when the addon named it.
        { kDrainSoul, kBeam, nullptr, nullptr, 0xA3F1F6A076FED61AULL, 0, 0, 0, kPurpleBeam | kNearBeam },
        // --- 26 Health Funnel ---
        { kHealthFunnel, kBeam, nullptr, nullptr, 0x954C8916D8292F1DULL, 0, 0, 0, kRedBeam | kNearBeam },
        // --- 27 Mind Flay --- (Beam_Purple above; kPurpleBeam picks Mind Flay when named)
        // --- 18 Chain Lightning ---
        { kChainLightning, kBeam, nullptr, nullptr, 0xD14FB60F5706BDD8ULL, 0, 0, 0, 0 },
        { kChainLightning, kBeam, nullptr, nullptr, 0x7F559266ACC4FE94ULL, 0, 0, 0, 0 },
    };
    constexpr int kRuleCount = static_cast<int>(sizeof(kRules) / sizeof(kRules[0]));
    bool g_tablesReady = false;
    bool g_ruleLogged[kRuleCount] = {};
    std::vector<unsigned> g_geoVerts;   // every vertex count the spellgeo table names, sorted

    bool GeoVertsKnown(unsigned v)
    {
        return v && std::binary_search(g_geoVerts.begin(), g_geoVerts.end(), v);
    }

    void ResolveTables()
    {
        if (g_tablesReady)
            return;
        g_tablesReady = true;
        const int ng = SpellGeoCount();
        int nt = 0;
        while (nt < 4096 && SpellTexSize(nt, nullptr, nullptr))
            ++nt;
        for (int r = 0; r < kRuleCount; ++r)
        {
            Rule& R = kRules[r];
            if (R.geo)
            {
                R.geoIdx = -1;
                for (int i = 0; i < ng; ++i)
                    if (strcmp(SpellGeoName(i), R.geo) == 0) { R.geoIdx = i; break; }
                if (R.geoIdx < 0)
                    Log("spelllight: geometry %s is not in the spellgeo table", R.geo);
            }
            if (R.tex)
            {
                R.texIdx = -1;
                for (int i = 0; i < nt; ++i)
                    if (strcmp(SpellTexName(i), R.tex) == 0) { R.texIdx = i; break; }
                if (R.texIdx < 0)
                    Log("spelllight: texture %s is not in the spelltex table", R.tex);
            }
        }
        g_geoVerts.clear();
        for (int i = 0; i < ng; ++i)
            g_geoVerts.push_back(SpellGeoVerts(i));
        std::sort(g_geoVerts.begin(), g_geoVerts.end());
        g_geoVerts.erase(std::unique(g_geoVerts.begin(), g_geoVerts.end()), g_geoVerts.end());
    }

    // v9: a rule's accepted vertex-buffer vertex counts (vbv, or vbv/vbv2/vbv3/vbv4). A draw's vbVerts is
    // the whole bound vertex buffer's count, so a model's every layer carries its model's count.
    bool VbvOk(const Rule& R, unsigned v)
    {
        if (!R.vbv)
            return true;
        return v == R.vbv || (R.vbv2 && v == R.vbv2) || (R.vbv3 && v == R.vbv3) || (R.vbv4 && v == R.vbv4);
    }

    // --- the live lights ----------------------------------------------------------------------------
    constexpr int    kMaxSlots = 32;
    constexpr double kFadeOut  = 0.20;   // seconds a light lingers after its last draw
    constexpr double kFadeIn   = 0.06;   // seconds to come up to full strength
    constexpr int    kMaxPts   = 256;    // vertices read from a matched draw (a trail ribbon is 108..136 long)
    constexpr int    kBeamPts  = 8;      // the most lights along one beam
    constexpr float  kBeamStep = 2.8f;   // yards between them

    struct Live
    {
        bool     used  = false;
        int      spell = 0;
        int      role  = kHand;
        bool     beam  = false;
        float    pos[3] = {};            // absolute world (hand, missile): this frame's mean centre
        float    a[3] = {}, b[3] = {};   // absolute world: the beam's two ends (this frame's farthest pair)
        double   born = 0.0, seen = 0.0;
        // this frame's accumulation
        unsigned frame = 0;
        float    sx = 0.0f, sy = 0.0f, sz = 0.0f;   // hand / missile: sum of the draws' centres
        int      sn = 0;
        float    csx = 0.0f, csy = 0.0f, csz = 0.0f;   // missile: the kCore draws' centres only
        int      csn = 0;
        float    fa[3] = {}, fb[3] = {};            // beam: the farthest pair so far this frame
        float    fbest = -1.0f;
        // v10: fire-missile particle spots (kFireTrail): a spot drawn for kStaticAfter seconds is a brazier
        struct StaticSpot { float x, y, z; double first, last; };
        StaticSpot spots[kMaxStatic];
        int      nSpots = 0;
        // v13: fire-trail missile motion (kFireTrail, missile role): the frame's accepted fire draws are
        // averaged (fx/fy/fz, fn) and checked next frame; an anchor (ax/ay/az, at) follows the mean while
        // the missile flies; if the mean stays within kStillRadius of it for kStillAfter seconds the fire
        // is a lingering one: the anchor becomes a linger spot (lx/ly/lz, live while lt > 0) and fire
        // draws near it are dropped until it has not been seen for kLingerLife seconds.
        float    fx = 0.0f, fy = 0.0f, fz = 0.0f;
        int      fn = 0;
        float    ax = 0.0f, ay = 0.0f, az = 0.0f;
        double   at = 0.0;
        float    lx = 0.0f, ly = 0.0f, lz = 0.0f;
        double   lt = 0.0;
    };
    Live g_live[kMaxSlots];
    unsigned g_frameNo = 0;
    // v11: taken once a frame in SpellLightFrameBegin. g_watch: watch the draws this frame (the player is
    // casting or channeling a spell we know, or a light is still alive); idle, the per-draw hook is one
    // branch. g_nightOn: NightOn() of this frame.
    bool  g_watch = false;
    float g_nightOn = 0.0f;

    Live* SlotOf(int spell, int role)
    {
        for (Live& L : g_live)
            if (L.used && L.spell == spell && L.role == role)
                return &L;
        for (Live& L : g_live)
            if (!L.used)
            {
                L = Live();
                L.used = true;
                L.spell = spell;
                L.role = role;
                L.born = Now();
                L.seen = L.born;
                return &L;
            }
        return nullptr;
    }

    float Len3(const float v[3]) { return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

    // v10: a fire-missile particle (kFireTrail) is a world fire (a brazier, a campfire) when it keeps being
    // drawn at the same spot: the spot's first sighting is remembered in the slot and the draw is dropped
    // once it has been seen there for kStaticAfter seconds. A particle that moves (the flying missile, the
    // hand's glow) makes a new spot every frame and is never dropped; the oldest-seen spot is forgotten
    // when the slot has kMaxStatic of them.
    bool FireSpotStatic(Live* L, const float p[3], double now)
    {
        int hit = -1;
        const float r2 = kStaticRadius * kStaticRadius;
        for (int i = 0; i < L->nSpots; ++i)
        {
            const float dx = L->spots[i].x - p[0], dy = L->spots[i].y - p[1], dz = L->spots[i].z - p[2];
            if (dx * dx + dy * dy + dz * dz <= r2) { hit = i; break; }
        }
        if (hit < 0)
        {
            if (L->nSpots >= kMaxStatic)
            {
                int old = 0;
                for (int i = 1; i < L->nSpots; ++i)
                    if (L->spots[i].last < L->spots[old].last)
                        old = i;
                hit = old;
            }
            else
                hit = L->nSpots++;
            L->spots[hit].x = p[0];
            L->spots[hit].y = p[1];
            L->spots[hit].z = p[2];
            L->spots[hit].first = now;
            L->spots[hit].last = now;
            return false;
        }
        if (now - L->spots[hit].last > 0.5)
            L->spots[hit].first = now;   // a fire seen again after a pause starts its clock over
        L->spots[hit].last = now;
        return now - L->spots[hit].first >= kStaticAfter;
    }

    // The night gate (v8): 0 by day, rising at [night] dusk and falling at dawn, 1 at night (sun.h's
    // NightWeight of the game clock's hour). Without the clock, 0: spell lights are a night effect only.
    float NightOn()
    {
        float hour = 0.0f;
        if (!ClientHour(hour))
            return 0.0f;
        const float w = NightWeight(hour);
        return w > 0.001f ? w : 0.0f;
    }

    // The spell the local player is casting or channeling, from the addon's comfyCast (cvars.cpp): the
    // spell's name in the client's language (English or Chinese), or -1 when none is known.
    // v9: the client clears the name at SPELLCAST_STOP (before the release swirls of the cast hand and
    // while the missile is still flying) and a channel may see a STOP between its channel events, so the
    // last known spell is kept for kCastGrace seconds after the name is cleared.
    // v10: a channel is sent as "channel:warlock" (the warlock's drains and Health Funnel, told apart by
    // the beam's texture) or "channel:other", because this client's channel bar text is the generic
    // "正在引导" instead of the spell's name. The resolved state is a SpellId, kChannelWarlock,
    // kChannelOther, or -1; every change of it is logged with the raw comfyCast text.
    constexpr double kCastGrace = 2.5;
    int CastSpell()
    {
        static int lastSpell = -1;
        static double lastAt = -1.0e30;
        static int loggedState = -2;
        const char* n = CVarsCastName();
        if (!n)
            n = "";
        int state = -1;
        if (n[0] && strncmp(n, "channel:", 8) == 0)
            state = strcmp(n, "channel:warlock") == 0 ? kChannelWarlock : kChannelOther;
        struct CastName { int spell; const char* en; const char* zh; };
        static const CastName kCast[] = {
            { kFireball,       "Fireball",        "\xE7\x81\xAB\xE7\x90\x83\xE6\x9C\xAF" },   // 火球术
            { kFrostbolt,      "Frostbolt",       "\xE5\xAF\x92\xE5\x86\xB0\xE7\xAE\xAD" },   // 寒冰箭
            { kPyroblast,      "Pyroblast",       "\xE7\x82\x8E\xE7\x88\x86\xE6\x9C\xAF" },   // 炎爆术
            { kArcaneMissiles, "Arcane Missiles", "\xE5\xA5\xA5\xE6\x9C\xAF\xE9\xA3\x9E\xE5\xBC\xB9" },   // 奥术飞弹
            { kShadowBolt,     "Shadow Bolt",     "\xE6\x9A\x97\xE5\xBD\xB1\xE7\xAE\xAD" },   // 暗影箭
            { kSoulFire,       "Soul Fire",       "\xE7\x81\xB5\xE9\xAD\x82\xE4\xB9\x8B\xE7\x81\xAB" },   // 灵魂之火
            { kDeathCoil,      "Death Coil",      "\xE6\xAD\xBB\xE4\xBA\xA1\xE7\xBA\xA0\xE7\xBC\xA0" },   // 死亡缠绕
            { kWrath,          "Wrath",           "\xE6\x84\xA4\xE6\x80\x92" },               // 愤怒
            { kLightningBolt,  "Lightning Bolt",  "\xE9\x97\xAA\xE7\x94\xB5\xE7\xAE\xAD" },   // 闪电箭
            { kDrainLife,      "Drain Life",      "\xE5\x90\xB8\xE5\x8F\x96\xE7\x94\x9F\xE5\x91\xBD" },   // 吸取生命
            { kDrainMana,      "Drain Mana",      "\xE5\x90\xB8\xE5\x8F\x96\xE6\xB3\x95\xE5\x8A\x9B" },   // 吸取法力
            { kDrainSoul,      "Drain Soul",      "\xE5\x90\xB8\xE5\x8F\x96\xE7\x81\xB5\xE9\xAD\x82" },   // 吸取灵魂
            { kHealthFunnel,   "Health Funnel",   "\xE7\x94\x9F\xE5\x91\xBD\xE9\x80\x9A\xE9\x81\x93" },   // 生命通道
            { kMindFlay,       "Mind Flay",       "\xE7\xB2\xBE\xE7\xA5\x9E\xE9\x9E\xAD\xE7\xAC\x9E" },   // 精神鞭笞
            { kChainLightning, "Chain Lightning", "\xE9\x97\xAA\xE7\x94\xB5\xE9\x93\xBE" },   // 闪电链
        };
        if (state < 0)
        {
            for (const CastName& c : kCast)
                if (strcmp(n, c.en) == 0 || strcmp(n, c.zh) == 0)
                {
                    state = c.spell;
                    break;
                }
        }
        int out;
        if (state >= 0)
        {
            lastSpell = state;
            lastAt = Now();
            out = state;
        }
        else if (n[0])
        {
            lastSpell = -1;   // another spell's name: no grace from an older cast
            out = -1;
        }
        else
        {
            out = (lastSpell >= 0 && Now() - lastAt <= kCastGrace) ? lastSpell : -1;
        }
        if (out != loggedState)
        {
            loggedState = out;
            if (g_cfg.spelllight.log)
            {
                const char* name = out < 0 ? "none"
                    : out == kChannelWarlock ? "warlock channel"
                    : out == kChannelOther ? "other channel" : kSpells[out].name;
                Log("spelllight: cast state -> %s (comfyCast '%s')", name, n);
            }
        }
        return out;
    }

    // v14: the draw's colour tint: the mean vertex diffuse colour (when the FVF has one) times
    // D3DRS_TEXTUREFACTOR. The warlock's drains share one beam texture (SoulBeam) and the game tints it per
    // spell: Drain Life green, Drain Soul purple. Returns false when the draw has neither a vertex colour
    // nor a texture factor (rgb stays white).
    bool DrawTint(IDirect3DDevice9* dev, UINT first, UINT nv, const void* up, UINT upStride, float rgb[3],
                  unsigned* outFvf, unsigned* outTf, float* outMat)
    {
        rgb[0] = rgb[1] = rgb[2] = 1.0f;
        if (outFvf) *outFvf = 0;
        if (outTf) *outTf = 0;
        if (outMat)
            for (int i = 0; i < 7; ++i)
                outMat[i] = 0.0f;
        if (!dev || !nv)
            return false;
        auto* d = dev->lpVtbl;
        DWORD tf = 0xFFFFFFFF;
        d->GetRenderState(dev, D3DRS_TEXTUREFACTOR, &tf);
        if (outTf) *outTf = static_cast<unsigned>(tf);
        const float tr = ((tf >> 16) & 0xFF) / 255.0f, tg = ((tf >> 8) & 0xFF) / 255.0f, tb = (tf & 0xFF) / 255.0f;
        DWORD fvf = 0;
        d->GetFVF(dev, &fvf);
        if (outFvf) *outFvf = static_cast<unsigned>(fvf);
        bool haveCol = false;
        float r = 0.0f, g = 0.0f, b = 0.0f;
        if (fvf & D3DFVF_DIFFUSE)
        {
            UINT off = 0;
            const DWORD pm = fvf & D3DFVF_POSITION_MASK;
            if (pm == D3DFVF_XYZ) off = 12;
            else if (pm == D3DFVF_XYZRHW) off = 16;
            else if (pm == D3DFVF_XYZB1) off = 16;
            else if (pm == D3DFVF_XYZB2) off = 20;
            else if (pm == D3DFVF_XYZB3) off = 24;
            else if (pm == D3DFVF_XYZB4) off = 28;
            else if (pm == D3DFVF_XYZB5) off = 32;
            else off = 0xFFFFFFFFu;
            if (off != 0xFFFFFFFFu)
            {
                if (fvf & D3DFVF_NORMAL) off += 12;
                if (fvf & D3DFVF_PSIZE) off += 4;
                const UINT n = nv < 64 ? nv : 64;
                IDirect3DVertexBuffer9* vb = nullptr;
                void* locked = nullptr;
                UINT stride = upStride;
                const unsigned char* base = static_cast<const unsigned char*>(up);
                if (!base)
                {
                    UINT voff = 0;
                    if (SUCCEEDED(d->GetStreamSource(dev, 0, &vb, &voff, &stride)) && vb && stride >= 12 &&
                        SUCCEEDED(vb->lpVtbl->Lock(vb, voff + first * stride, n * stride, &locked, D3DLOCK_READONLY)) &&
                        locked)
                    {
                        base = static_cast<const unsigned char*>(locked);
                    }
                    else
                    {
                        if (locked && vb) vb->lpVtbl->Unlock(vb);
                        if (vb) vb->lpVtbl->Release(vb);
                        vb = nullptr;
                    }
                }
                else
                    base += first * stride;
                if (base && off + 4 <= stride)
                {
                    double sr = 0.0, sg = 0.0, sb = 0.0;
                    UINT cnt = 0;
                    for (UINT i = 0; i < n; ++i)
                    {
                        DWORD c = 0;
                        memcpy(&c, base + i * stride + off, 4);
                        sr += ((c >> 16) & 0xFF) / 255.0;
                        sg += ((c >> 8) & 0xFF) / 255.0;
                        sb += (c & 0xFF) / 255.0;
                        ++cnt;
                    }
                    if (cnt)
                    {
                        r = static_cast<float>(sr / cnt);
                        g = static_cast<float>(sg / cnt);
                        b = static_cast<float>(sb / cnt);
                        haveCol = true;
                    }
                }
                if (locked && vb) vb->lpVtbl->Unlock(vb);
                if (vb) vb->lpVtbl->Release(vb);
            }
        }
        // v14b: the beam has no vertex colour and a white texture factor; the colour is the fixed-function
        // material (lighting on, D3DMATERIAL9 emissive or diffuse) that the client sets for the spell.
        DWORD lighting = 0;
        d->GetRenderState(dev, D3DRS_LIGHTING, &lighting);
        D3DMATERIAL9 mat = {};
        const bool haveMat = SUCCEEDED(d->GetMaterial(dev, &mat));
        bool haveMatCol = false;
        float mr = 1.0f, mg = 1.0f, mb = 1.0f;
        if (lighting && haveMat)
        {
            const float er = mat.Emissive.r, eg = mat.Emissive.g, eb = mat.Emissive.b;
            const float dr = mat.Diffuse.r, dg = mat.Diffuse.g, db = mat.Diffuse.b;
            if (er + eg + eb > 0.002f)
            {
                mr = er; mg = eg; mb = eb; haveMatCol = true;
            }
            else if (dr + dg + db > 0.002f && (fabsf(dr - 1.0f) + fabsf(dg - 1.0f) + fabsf(db - 1.0f)) > 0.002f)
            {
                mr = dr; mg = dg; mb = db; haveMatCol = true;
            }
        }
        if (outMat)
        {
            outMat[0] = mat.Diffuse.r; outMat[1] = mat.Diffuse.g; outMat[2] = mat.Diffuse.b;
            outMat[3] = mat.Emissive.r; outMat[4] = mat.Emissive.g; outMat[5] = mat.Emissive.b;
            outMat[6] = lighting ? 1.0f : 0.0f;
        }
        if (haveMatCol)
        {
            rgb[0] = mr;
            rgb[1] = mg;
            rgb[2] = mb;
            return true;
        }
        rgb[0] = (haveCol ? r : 1.0f) * tr;
        rgb[1] = (haveCol ? g : 1.0f) * tg;
        rgb[2] = (haveCol ? b : 1.0f) * tb;
        return haveCol || tf != 0xFFFFFFFF;
    }

    // v10/v12: the spell a rule gives this draw: the rule's own spell, or the player's cast spell for the
    // shared rules (kCastFire, kCastShadow, the beams resolved by texture). cs is the resolved cast state
    // (CastSpell()); the rule-selection loop has already checked that cs is one the rule accepts.
    // v14: drain is the spell a SoulBeam draw during a warlock channel is (Drain Life or Drain Soul, from
    // DrawTint).
    int RuleSpell(const Rule& R, int cs, int drain = kDrainLife)
    {
        if (R.flags & kCastFire)
            return cs == kFireball || cs == kPyroblast || cs == kSoulFire ? cs : kFireball;
        if (R.flags & kCastShadow)
            return cs == kFrostbolt ? kFrostbolt : kShadowBolt;
        if (R.flags & kCastDrain)
            return cs == kHealthFunnel ? kHealthFunnel : cs == kDrainSoul ? kDrainSoul : cs == kChannelWarlock ? drain : kDrainLife;
        if (R.flags & kDrainGlow)
            return cs == kDrainSoul ? kDrainSoul : cs == kChannelWarlock ? drain : kDrainLife;
        if (R.flags & kPurpleBeam)
            return cs == kMindFlay ? kMindFlay : kDrainSoul;
        if (R.flags & kManaBeam)
            return kDrainMana;
        if (R.flags & kRedBeam)
            return kHealthFunnel;
        return R.spell;
    }

    // v12: only the player's own cast lights up, whether or not the player is casting; other units' spell
    // effects never light. The rule's spell must be the player's cast state: the shared rules take it
    // (RuleSpell), a warlock channel covers its four spells, and Chain Lightning's hand is Lightning Bolt's
    // models.
    bool OwnCastOk(const Rule& R, int cs, int drain = kDrainLife)
    {
        if (cs < 0 || cs == kChannelOther)
            return false;
        const int sp = RuleSpell(R, cs, drain);
        if (cs == sp)
            return true;
        if (cs == kChannelWarlock)
            return sp == kDrainLife || sp == kDrainSoul || sp == kDrainMana || sp == kHealthFunnel;
        if (cs == kChainLightning && sp == kLightningBolt)
            return true;
        return false;
    }

    bool NearIdentity(const D3DMATRIX& m)
    {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
            {
                const float want = r == c ? 1.0f : 0.0f;
                if (fabsf(m.m[r][c] - want) > 1e-4f)
                    return false;
            }
        return true;
    }

    // Fixed-function draws with an identity world matrix may be in view space: the client's ribbon renderer
    // builds its vertices in camera space (the Shadow Bolt hand swirl, the Drain Life beam), while its
    // particle quads are in camera-relative world space. Try the view-space reading and keep it when its
    // nearest vertex is nearer to the player than the world-space reading's (a spell effect starts at its
    // caster). v4 took the view-space numbers for world positions: the hand swirl landed 80 yards up in the
    // sky, the beam 75 yards past the player, and the missile light (their mean) vanished after launch.
    bool AdjustViewSpace(float* pts, int np, const D3DMATRIX& world, bool hadVs, const float cam[3], bool haveCam,
                         const float player[3], bool havePlayer)
    {
        if (hadVs || !NearIdentity(world) || !haveCam || !havePlayer)
            return false;
        float vp[kMaxPts * 3];
        for (int i = 0; i < np; ++i)
        {
            float o[3];
            if (!LampViewToCamRel(&pts[i * 3], o))
                return false;
            vp[i * 3] = o[0];
            vp[i * 3 + 1] = o[1];
            vp[i * 3 + 2] = o[2];
        }
        auto nearest = [&](const float* p) -> float
        {
            float best = 1e30f;
            for (int i = 0; i < np; ++i)
            {
                const float dx = p[i * 3] + cam[0] - player[0], dy = p[i * 3 + 1] + cam[1] - player[1],
                            dz = p[i * 3 + 2] + cam[2] - player[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < best)
                    best = d2;
            }
            return best;
        };
        if (nearest(vp) < nearest(pts))
        {
            memcpy(pts, vp, sizeof(float) * 3 * np);
            return true;
        }
        return false;
    }

    // --- diagnostics (v2; v10: distance and the rejecting flag) -------------------------------------
    unsigned g_nAdd = 0;                 // additive draws that passed the gate
    unsigned g_nGate = 0;                // draws seen at all (non-zero vertex count)
    unsigned g_nTexNeg1 = 0, g_nTexNeg2 = 0, g_nNoTex = 0;
    unsigned g_nVbHash = 0, g_nGeoFound = 0;
    unsigned g_nMatched = 0;
    unsigned g_nRole[kSpellCount][3] = {};
    unsigned g_nPtsFail = 0, g_nCamFail = 0, g_nNearFail = 0, g_nNoSlot = 0;
    unsigned g_nStaticDrop = 0;          // v10: fire particles dropped as static world fires (braziers)
    unsigned g_nGathered = 0;
    unsigned g_diagLogged = 0;
    unsigned g_diagWin = 0;                        // lines written in this 30 s window
    std::unordered_set<unsigned long long> g_diagSeen;   // signatures logged once this session

    // One line per distinct draw signature per session (the texture by its top-mip hash, so the same texture
    // is the same line across sessions), at most 400 lines per 30 s window. A signature the budget turned
    // away is not marked seen and is logged in a later window. v10: the line carries the draw's distance
    // from the player, probed once (the same LampDrawPoints call the matched path makes) per new signature.
    void DiagDraw(IDirect3DDevice9* dev, bool indexed, UINT first, UINT nv, const void* upData, UINT upStride,
                  const char* kind, bool vs, bool up, UINT vbVerts, UINT stride, int geo,
                  unsigned long long vbHash, IDirect3DBaseTexture9* tex, UINT tw, UINT th, unsigned fmt, int ti,
                  DWORD blend, DWORD src, DWORD dst, DWORD zw, const char* verdict)
    {
        if (!g_cfg.spelllight.log || g_diagWin >= 400)
            return;
        const unsigned long long hash = tex ? SpellTexFingerprint(tex) : 0ULL;
        unsigned long long k = 1469598103934665603ULL;
        auto mix = [&](unsigned long long v) { k ^= v; k *= 1099511628211ULL; };
        mix(hash); mix(ti >= 0 ? static_cast<unsigned long long>(ti) : ti == -1 ? 1000001ULL : 1000002ULL);
        mix(nv); mix(vbVerts); mix(static_cast<unsigned long long>(geo + 2));
        mix(vs ? 1 : 0); mix(up ? 1 : 0); mix(tw); mix(th); mix(fmt); mix(blend); mix(src); mix(dst); mix(zw);
        if (!g_diagSeen.insert(k).second)
            return;
        if (g_diagSeen.size() > 12000)
            g_diagSeen.clear();
        ++g_diagLogged;
        ++g_diagWin;
        float dist = -1.0f;
        if (dev && nv)
        {
            D3DMATRIX world;
            dev->lpVtbl->GetTransform(dev, D3DTS_WORLD, &world);
            IDirect3DVertexShader9* vs2 = nullptr;
            if (FAILED(dev->lpVtbl->GetVertexShader(dev, &vs2)))
                vs2 = nullptr;
            LampDraw ld = {};
            ld.indexed = indexed;
            ld.first = upData ? 0 : first;
            ld.nv = nv;
            ld.up = upData;
            ld.upStride = upStride;
            ld.world = &world;
            ld.vs = vs2;
            float p[kMaxPts * 3];
            int np = 0;
            if (LampDrawPoints(dev, ld, p, kMaxPts, &np) && np > 0)
            {
                float cam[3], player[3];
                const bool haveCam = ClientCamera(cam);
                const bool havePlayer = ClientPlayer(player, nullptr);
                AdjustViewSpace(p, np, world, vs2 != nullptr, cam, haveCam, player, havePlayer);
                if (haveCam && havePlayer)
                {
                    float cx = 0.0f, cy = 0.0f, cz = 0.0f;
                    for (int i = 0; i < np; ++i)
                    {
                        cx += p[i * 3];
                        cy += p[i * 3 + 1];
                        cz += p[i * 3 + 2];
                    }
                    cx /= static_cast<float>(np);
                    cy /= static_cast<float>(np);
                    cz /= static_cast<float>(np);
                    const float dx = cx + cam[0] - player[0], dy = cy + cam[1] - player[1], dz = cz + cam[2] - player[2];
                    dist = sqrtf(dx * dx + dy * dy + dz * dz);
                }
            }
            if (vs2)
                vs2->lpVtbl->Release(vs2);
        }
        Log("spelllight: draw %s nv=%u %s%s vb=%u stride=%u geo=%s vbh=0x%016llX tex %ux%u fmt=%u hash=0x%016llX spelltex=%d(%s) "
            "blend=%u src=%u dst=%u zw=%u dist=%.1f -> %s",
            kind, nv, vs ? "shader" : "fixed", up ? " UP" : "", vbVerts, stride,
            geo >= 0 ? SpellGeoName(geo) : "-", vbHash, tw, th, fmt, hash, ti,
            ti >= 0 ? SpellTexName(ti) : ti == -1 ? "not in table" : "deferred", blend, src, dst, zw, dist, verdict);
    }
}

void SpellLightNoteDraw(IDirect3DDevice9* dev, bool indexed, UINT first, UINT nv, const void* up, UINT upStride)
{
    if (!dev || !g_cfg.master || !g_cfg.spelllight.enabled || !nv)
        return;
    // v11: one branch while the player casts nothing and no light is alive (see g_watch, SpellLightFrameBegin).
    // The client makes 700-1400 draw calls a frame; the night weight and the cast state are taken once a
    // frame there, not here.
    if (!g_watch)
        return;
    ++g_nGate;
    auto* d = dev->lpVtbl;

    // Additive draws: blend on, ADD, destination ONE. Depth writes are allowed (logged, not filtered):
    // v1 dropped every draw that wrote depth.
    DWORD blend = 0, dst = 0, op = D3DBLENDOP_ADD, zw = 1, src = 0;
    d->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
    if (!blend)
        return;
    d->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
    if (dst != D3DBLEND_ONE)
        return;
    d->GetRenderState(dev, D3DRS_BLENDOP, &op);
    if (op != D3DBLENDOP_ADD)
        return;
    if (g_cfg.spelllight.log)
    {
        // v11: only the draw log names these two; without logging they are not queried.
        d->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zw);
        d->GetRenderState(dev, D3DRS_SRCBLEND, &src);
    }
    ++g_nAdd;

    ResolveTables();
    const double now = Now();

    // Fixed-function UP draws start at vertex 0 of the array the client handed us (v1 offset them by the
    // minimum index, which is an index into that array, not a vertex offset).
    if (up)
        first = 0;

    // The draw's texture (spelltex.cpp's table).
    IDirect3DBaseTexture9* tex = nullptr;
    if (FAILED(d->GetTexture(dev, 0, &tex)))
        tex = nullptr;
    int ti = tex ? SpellTexIndex(tex) : -1;
    UINT tw = 0, th = 0;
    unsigned fmt = 0;
    if (tex)
    {
        if (tex->lpVtbl->GetType(tex) == D3DRTYPE_TEXTURE)
        {
            D3DSURFACE_DESC td = {};
            auto* t2 = reinterpret_cast<IDirect3DTexture9*>(tex);
            if (SUCCEEDED(t2->lpVtbl->GetLevelDesc(t2, 0, &td)))
                tw = td.Width, th = td.Height, fmt = static_cast<unsigned>(td.Format);
        }
        else
            ++g_nNoTex;
    }
    if (!tex)
        ++g_nNoTex;
    else if (ti == -1)
        ++g_nTexNeg1;
    else if (ti == -2)
        ++g_nTexNeg2;

    // The draw's vertex shader and, for a draw from a vertex buffer, its geometry (spellgeo.cpp's table).
    IDirect3DVertexShader9* vs = nullptr;
    if (FAILED(d->GetVertexShader(dev, &vs)))
        vs = nullptr;
    int geo = -1;
    unsigned vbVerts = 0, vbStride = 0;
    unsigned long long vbHash = 0;
    // Geometry (spellgeo.cpp's table) is only a model's own vertex array: shader draws from a vertex buffer,
    // and only when the vertex count is one the table names (a Lock of the buffer is a GPU readback, and the
    // login scene's fixed-function glows and models share buffers with every count there is: v2 locked them
    // every draw and ran at 1-2 fps).
    if (vs && !up)
    {
        IDirect3DVertexBuffer9* vb = nullptr;
        UINT off = 0, stride = 0;
        if (SUCCEEDED(d->GetStreamSource(dev, 0, &vb, &off, &stride)) && vb)
        {
            D3DVERTEXBUFFER_DESC vd = {};
            if (stride >= 12 && SUCCEEDED(vb->lpVtbl->GetDesc(vb, &vd)))
            {
                vbVerts = vd.Size / stride;
                vbStride = stride;
                if (GeoVertsKnown(vbVerts))
                {
                    geo = SpellAboveGeoOfVB(vb, vbVerts, stride, &vbHash);
                    ++g_nVbHash;
                }
                // A buffer larger than the model: the draw's own vertices, when it starts at vertex 0.
                if (geo < 0 && first == 0 && nv != vbVerts && nv < vbVerts && GeoVertsKnown(nv))
                {
                    geo = SpellAboveGeoOfVB(vb, nv, stride, &vbHash);
                    ++g_nVbHash;
                }
            }
            vb->lpVtbl->Release(vb);
        }
    }
    if (geo >= 0)
        ++g_nGeoFound;

    // Which rules fit this draw. A texture outside the spelltex table is identified by its top-mip
    // fingerprint (SpellTexIndex has just read it, so the fingerprint is already cached).
    unsigned long long fp = (tex && ti < 0) ? SpellTexFingerprint(tex) : 0ULL;
    // v15: the client keeps one texture object for the beam pictures of the same size and format
    // (SoulBeam and Beam_Purple are both 256x64 DXT1) and writes the new picture into it, so the cached
    // fingerprint stayed on the first drain's picture and every later drain matched the first drain's
    // rule. Re-hash a beam-sized texture (SpellTexRecheck throttles to 0.25 s per object) before the
    // rules read its fingerprint.
    if (tex && tw == 256 && th == 64 && fmt == static_cast<unsigned>(D3DFMT_DXT1))
    {
        const int before = ti;
        SpellTexRecheck(tex);
        ti = SpellTexIndex(tex);
        const unsigned long long fpNow = ti < 0 ? SpellTexFingerprint(tex) : 0ULL;
        if (g_cfg.spelllight.log && fpNow != fp)
            Log("spelllight: beam texture re-hashed: hash 0x%016llX -> 0x%016llX (spelltex %d -> %d)", fp, fpNow,
                before, ti);
        fp = fpNow;
    }
    int cand[kRuleCount];
    int nc = 0;
    for (int r = 0; r < kRuleCount; ++r)
    {
        const Rule& R = kRules[r];
        bool hit = false;
        if (R.geoIdx >= 0 && geo == R.geoIdx)
            hit = true;
        if (!hit && R.hash && fp == R.hash)
            hit = true;
        if (!hit && R.texIdx >= 0 && ti == R.texIdx)
        {
            if (!R.v0)
                hit = true;
            else
            {
                auto countOk = [&](unsigned v) { return v && (v == R.v0 || (R.v1 && v == R.v1)); };
                hit = countOk(nv) || countOk(vbVerts);
            }
        }
        if (hit && !VbvOk(R, vbVerts))
            hit = false;
        if (!hit)
            continue;
        cand[nc++] = r;
    }
    if (nc == 0)
    {
        DiagDraw(dev, indexed, first, nv, up, upStride,
                 indexed ? (up ? "DrawIndexedUP" : "DrawIndexed") : (up ? "DrawUP" : "Draw"), vs != nullptr,
                 up != nullptr, vbVerts, vbStride, geo, vbHash, tex, tw, th, fmt, ti, blend, src, dst, zw, "no rule");
        if (tex)
            tex->lpVtbl->Release(tex);
        if (vs)
            vs->lpVtbl->Release(vs);
        return;
    }

    // Read the draw's vertices and place them in the world.
    D3DMATRIX world;
    d->GetTransform(dev, D3DTS_WORLD, &world);
    LampDraw ld = {};
    ld.indexed = indexed;
    ld.first = first;
    ld.nv = nv;
    ld.up = up;
    ld.upStride = upStride;
    ld.world = &world;
    ld.vs = vs;
    ld.fogColor = 0;
    float pts[kMaxPts * 3];
    int np = 0;
    const bool ok = LampDrawPoints(dev, ld, pts, kMaxPts, &np);
    const bool hadVs = vs != nullptr;
    if (!ok || np <= 0)
    {
        ++g_nPtsFail;
        DiagDraw(dev, indexed, first, nv, up, upStride,
                 indexed ? (up ? "DrawIndexedUP" : "DrawIndexed") : (up ? "DrawUP" : "Draw"), hadVs,
                 up != nullptr, vbVerts, vbStride, geo, vbHash, tex, tw, th, fmt, ti, blend, src, dst, zw,
                 "MATCH but LampDrawPoints read no vertex");
        if (vs)
            vs->lpVtbl->Release(vs);
        if (tex)
            tex->lpVtbl->Release(tex);
        return;
    }

    // The camera and the player: needed to place fixed-function draws and to pick their role.
    float cam[3];
    const bool haveCam = ClientCamera(cam);
    float player[3];
    const bool havePlayer = ClientPlayer(player, nullptr);

    const bool viewSpace = AdjustViewSpace(pts, np, world, hadVs, cam, haveCam, player, havePlayer);

    // The draw's own centre (camera-relative).
    float cx = 0.0f, cy = 0.0f, cz = 0.0f;
    for (int i = 0; i < np; ++i)
    {
        cx += pts[i * 3];
        cy += pts[i * 3 + 1];
        cz += pts[i * 3 + 2];
    }
    cx /= static_cast<float>(np);
    cy /= static_cast<float>(np);
    cz /= static_cast<float>(np);

    float distPlayer = -1.0f;
    if (haveCam && havePlayer)
    {
        const float dx = cx + cam[0] - player[0], dy = cy + cam[1] - player[1], dz = cz + cam[2] - player[2];
        distPlayer = sqrtf(dx * dx + dy * dy + dz * dz);
    }
    const bool nearby = distPlayer >= 0.0f && distPlayer <= kHandRadius;
    const bool tight = distPlayer >= 0.0f && distPlayer <= kTightRadius;
    // v9: the nearest vertex to the player (a beam's caster end), for kNearBeam.
    float nearDist = -1.0f;
    if (haveCam && havePlayer)
    {
        float best = 1e30f;
        for (int i = 0; i < np; ++i)
        {
            const float dx = pts[i * 3] + cam[0] - player[0], dy = pts[i * 3 + 1] + cam[1] - player[1],
                        dz = pts[i * 3 + 2] + cam[2] - player[2];
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best)
                best = d2;
        }
        nearDist = sqrtf(best);
    }

    // Pick the first candidate whose flags pass. v9: the shared-effect rules only fire while their own
    // spell is cast (CastSpell() with its grace period); a rule for another spell is skipped, never given
    // the rule's default spell (v8's purple Shadow Bolt flash on a Frostbolt release, green Drain Life on
    // a Drain Soul channel). v10: a warlock channel is kChannelWarlock and the beam's texture picks the
    // drain; no missile light is placed beyond kMissileRadius yards; the first rejected candidate's flag
    // goes into the draw log.
    int castNow = -3;
    auto cast = [&]() -> int
    {
        if (castNow == -3)
            castNow = CastSpell();
        return castNow;
    };
    // v14: the warlock's drains share one beam texture (SoulBeam) and the game tints it per spell: Drain
    // Life green, Drain Soul purple, Drain Mana blue, Health Funnel red. Read the draw's tint once when a
    // warlock channel is being resolved and take the spell from its hue; the tint is logged.
    int drainSpell = kDrainLife;
    bool tintTried = false;
    auto drainByTint = [&]() -> int
    {
        if (!tintTried)
        {
            tintTried = true;
            float rgb[3], mat[7] = {};
            unsigned fvf = 0, tf = 0;
            const bool got = DrawTint(dev, first, nv, up, upStride, rgb, &fvf, &tf, mat);
            if (got)
            {
                const float r = rgb[0], g = rgb[1], b = rgb[2];
                if (g >= b && g >= r)
                    drainSpell = kDrainLife;      // green
                else if (b >= g)
                    drainSpell = r > g ? kDrainSoul : kDrainMana;   // purple / blue
                else if (r > g && r > b)
                    drainSpell = kHealthFunnel;   // red
                else
                    drainSpell = kDrainLife;
            }
            if (g_cfg.spelllight.log)
            {
                static double lastTintLog = 0.0;
                if (now - lastTintLog > 0.5)
                {
                    lastTintLog = now;
                    DWORD a1 = 0, a2 = 0, op = 0;
                    d->GetTextureStageState(dev, 0, D3DTSS_COLORARG1, &a1);
                    d->GetTextureStageState(dev, 0, D3DTSS_COLORARG2, &a2);
                    d->GetTextureStageState(dev, 0, D3DTSS_COLOROP, &op);
                    DWORD b1 = 0, b2 = 0, bop = 0;
                    d->GetTextureStageState(dev, 1, D3DTSS_COLORARG1, &b1);
                    d->GetTextureStageState(dev, 1, D3DTSS_COLORARG2, &b2);
                    d->GetTextureStageState(dev, 1, D3DTSS_COLOROP, &bop);
                    Log("spelllight: beam tint %.2f %.2f %.2f (fvf 0x%X, tf 0x%08X, stage %u/%u/%u, stage1 %u/%u/%u, "
                        "lit %u, mat d %.2f %.2f %.2f e %.2f %.2f %.2f) -> %s",
                        rgb[0], rgb[1], rgb[2], fvf, tf, static_cast<unsigned>(a1), static_cast<unsigned>(a2),
                        static_cast<unsigned>(op), static_cast<unsigned>(b1), static_cast<unsigned>(b2),
                        static_cast<unsigned>(bop), mat[6] > 0.5f ? 1u : 0u, mat[0], mat[1], mat[2], mat[3], mat[4],
                        mat[5], kSpells[drainSpell].name);
                }
            }
        }
        return drainSpell;
    };
    auto drainFor = [&](int cs) -> int { return cs == kChannelWarlock ? drainByTint() : kDrainLife; };
    int rule = -1;
    char why[160] = "";
    auto reject = [&](const char* s)
    {
        if (!why[0])
        {
            strncpy(why, s, sizeof(why) - 1);
            why[sizeof(why) - 1] = 0;
        }
    };
    for (int i = 0; i < nc; ++i)
    {
        const Rule& R = kRules[cand[i]];
        if (R.flags & kCastFire)
        {
            const int cs = cast();
            if (cs != kFireball && cs != kPyroblast && cs != kSoulFire)
            {
                reject("kCastFire: not casting Fireball / Pyroblast / Soul Fire");
                continue;
            }
        }
        if (R.flags & kCastShadow)
        {
            const int cs = cast();
            if (cs != kShadowBolt && cs != kFrostbolt)
            {
                reject("kCastShadow: not casting Shadow Bolt / Frostbolt");
                continue;
            }
        }
        if (R.flags & kCastDrain)
        {
            const int cs = cast();
            if (cs != kDrainLife && cs != kDrainSoul && cs != kHealthFunnel && cs != kChannelWarlock)
            {
                reject("kCastDrain: not a warlock channel");
                continue;
            }
        }
        if (R.flags & kDrainGlow)
        {
            const int cs = cast();
            if (cs != kDrainLife && cs != kDrainSoul && cs != kChannelWarlock)
            {
                reject("kDrainGlow: not a warlock channel");
                continue;
            }
        }
        if (R.flags & kPurpleBeam)
        {
            const int cs = cast();
            if (cs != kMindFlay && cs != kDrainSoul && cs != kChannelWarlock)
            {
                reject("kPurpleBeam: not a warlock channel or Mind Flay");
                continue;
            }
        }
        if (R.flags & kManaBeam)
        {
            const int cs = cast();
            if (cs != kDrainMana && cs != kChannelWarlock)
            {
                reject("kManaBeam: not a warlock channel");
                continue;
            }
        }
        if (R.flags & kRedBeam)
        {
            const int cs = cast();
            if (cs != kHealthFunnel && cs != kChannelWarlock)
            {
                reject("kRedBeam: not Health Funnel or a warlock channel");
                continue;
            }
        }
        if (!OwnCastOk(R, cast(), drainFor(cast())))
        {
            reject("not the player's cast");
            continue;
        }
        if ((R.flags & kCastArcane) && cast() != kArcaneMissiles)
        {
            reject("kCastArcane: not channeling Arcane Missiles");
            continue;
        }
        if ((R.flags & kCastFrost) && cast() != kFrostbolt)
        {
            reject("kCastFrost: not casting Frostbolt");
            continue;
        }
        if ((R.flags & kFixed) && vbVerts != 0)
        {
            reject("kFixed: vertex-buffer draw");
            continue;
        }
        if ((R.flags & kNearBeam) && !(nearDist >= 0.0f && nearDist <= kBeamNearRadius))
        {
            if (nearDist >= 0.0f)
                ++g_nNearFail;
            char one[64];
            snprintf(one, sizeof(one), "kNearBeam: nearest vertex %.1f yd away", nearDist);
            reject(one);
            continue;
        }
        if (R.flags & kNearPlayer)
        {
            if (!nearby)
            {
                if (distPlayer >= 0.0f)
                    ++g_nNearFail;
                char one[64];
                snprintf(one, sizeof(one), "kNearPlayer: centre %.1f yd away", distPlayer);
                reject(one);
                continue;
            }
        }
        if ((R.flags & kHandTight) && !tight)
        {
            if (distPlayer >= 0.0f)
                ++g_nNearFail;
            char one[64];
            snprintf(one, sizeof(one), "kHandTight: centre %.1f yd away", distPlayer);
            reject(one);
            continue;
        }
        const int role0 = ((R.flags & kRoleByPlayer) && !nearby) ? kMissile : R.role;
        if (role0 == kMissile && !(distPlayer >= 0.0f && distPlayer <= kMissileRadius))
        {
            char one[64];
            snprintf(one, sizeof(one), "kMissileRadius: centre %.1f yd away", distPlayer);
            reject(one);
            continue;
        }
        rule = cand[i];
        break;
    }
    if (rule < 0)
    {
        char verdict[224];
        snprintf(verdict, sizeof(verdict), "rule candidate rejected by %s", why[0] ? why : "its flags");
        DiagDraw(dev, indexed, first, nv, up, upStride,
                 indexed ? (up ? "DrawIndexedUP" : "DrawIndexed") : (up ? "DrawUP" : "Draw"), hadVs,
                 up != nullptr, vbVerts, vbStride, geo, vbHash, tex, tw, th, fmt, ti, blend, src, dst, zw, verdict);
        if (vs)
            vs->lpVtbl->Release(vs);
        if (tex)
            tex->lpVtbl->Release(tex);
        return;
    }
    if (vs)
        vs->lpVtbl->Release(vs);
    if (tex)
        tex->lpVtbl->Release(tex);

    const Rule& R = kRules[rule];
    // A rule shared by a family of spells takes the spell the player is casting (v8): the fire hand textures
    // pick Fireball / Pyroblast / Soul Fire, shockwave10 picks Shadow Bolt / Frostbolt, SoulBeam picks Drain
    // Life / Drain Soul (v10: Health Funnel / Drain Soul by the addon's name, otherwise Drain Life; the
    // purple beam Mind Flay or Drain Soul; the mana beam Drain Mana; the red beam Health Funnel). Without a
    // cast name they keep the rule's own spell. v12: RuleSpell, shared with OwnCastOk.
    int spell = RuleSpell(R, cast(), drainFor(cast()));
    if (spell < 0 || spell >= kSpellCount)
        spell = R.spell;
    const int role = ((R.flags & kRoleByPlayer) && !nearby) ? kMissile : R.role;
    const SpellDef& S = kSpells[spell];
    const char* roleName = role == kHand ? "hand" : role == kMissile ? "missile" : "beam";
    ++g_nMatched;
    ++g_nRole[spell][role];
    if (!g_ruleLogged[rule])
    {
        g_ruleLogged[rule] = true;
        Log("spelllight: %s %s matched by %s (geo %s, tex %s, hash 0x%016llX): %u verts, %d points read, %s draw%s, "
            "%.1f yd from the player",
            S.name, roleName, R.geoIdx >= 0 && geo == R.geoIdx ? "model" : R.hash ? "texture fingerprint" : "texture",
            geo >= 0 ? SpellGeoName(geo) : "-", ti >= 0 ? SpellTexName(ti) : "-", fp, nv, np,
            hadVs ? "shader" : "fixed-function", viewSpace ? " (view space)" : "", distPlayer);
    }
    else if (g_cfg.spelllight.log)
    {
        static double lastLog = 0.0;
        if (now - lastLog > 0.5)
        {
            lastLog = now;
            Log("spelllight: %s %s (tex %s): %u verts, %d points read, centre camera-relative (%.1f %.1f %.1f), %.1f yd from the player%s",
                S.name, roleName, ti >= 0 ? SpellTexName(ti) : "-", nv, np, cx, cy, cz, distPlayer,
                viewSpace ? " (view space)" : "");
        }
    }
    if (!haveCam)
    {
        ++g_nCamFail;
        Log("spelllight: %s %s matched, but the camera could not be read: no light placed", S.name, roleName);
        return;
    }

    Live* L = SlotOf(spell, role);
    if (!L)
    {
        ++g_nNoSlot;
        return;
    }
    // v10: a static world fire (kFireTrail) is dropped before it refreshes the light, so it never keeps a
    // light alive; L->seen is set only by the draws that actually place the light.
    const bool wasAlive = L->seen > 0.0 && now - L->seen < kFadeOut;
    if (L->frame != g_frameNo)
    {
        L->frame = g_frameNo;
        L->sx = L->sy = L->sz = 0.0f;
        L->sn = 0;
        L->csx = L->csy = L->csz = 0.0f;
        L->csn = 0;
        L->fbest = -1.0f;
    }

    if (role == kBeam)
    {
        if (!wasAlive)
            L->born = now;   // a new cast after the last one faded
        L->seen = now;
        // This draw's two farthest vertices; the beam is the farthest pair over the whole frame.
        int ia = 0, ib = np > 1 ? 1 : 0;
        float best = -1.0f;
        for (int i = 0; i < np; ++i)
            for (int j = i + 1; j < np; ++j)
            {
                const float dx = pts[i * 3] - pts[j * 3], dy = pts[i * 3 + 1] - pts[j * 3 + 1],
                            dz = pts[i * 3 + 2] - pts[j * 3 + 2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 > best) { best = d2; ia = i; ib = j; }
            }
        if (best > L->fbest)
        {
            L->fbest = best;
            for (int c = 0; c < 3; ++c)
            {
                L->fa[c] = pts[ia * 3 + c] + cam[c];
                L->fb[c] = pts[ib * 3 + c] + cam[c];
            }
        }
        for (int c = 0; c < 3; ++c)
        {
            L->a[c] = L->fa[c];
            L->b[c] = L->fb[c];
        }
        L->beam = true;
    }
    else
    {
        // The draw's place in the world. A hand is many small pieces: the mean centre of every matched draw
        // of the frame. A missile's trail ribbon runs from the caster to the bolt, so its mean centre sits
        // halfway down the trail: v5 put the light there and it trailed behind the bolt. A missile draw that
        // is not the bolt itself (no kCore) therefore contributes its leading end, the vertex farthest from
        // the player, which is at the bolt. The bolt's own draws (kCore) win over the trail when there are
        // any.
        float wx = cx + cam[0], wy = cy + cam[1], wz = cz + cam[2];
        if (role == kMissile && !(R.flags & kCore) && havePlayer)
        {
            int lead = 0;
            float best = -1.0f;
            for (int i = 0; i < np; ++i)
            {
                const float dx = pts[i * 3] + cam[0] - player[0], dy = pts[i * 3 + 1] + cam[1] - player[1],
                            dz = pts[i * 3 + 2] + cam[2] - player[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 > best) { best = d2; lead = i; }
            }
            wx = pts[lead * 3] + cam[0];
            wy = pts[lead * 3 + 1] + cam[1];
            wz = pts[lead * 3 + 2] + cam[2];
        }
        // v10: the HD fireball / pyroblast missile is drawn as fire particles; the same textures are drawn
        // by every brazier and campfire. A spot that stays put for kStaticAfter seconds is a world fire.
        // v13: a fire-trail missile draw near a lingering fire (the fireball's impact burst, found in
        // SpellLightFrameBegin) is dropped too, and keeps the linger spot alive while it burns.
        if (R.flags & kFireTrail)
        {
            const float wp[3] = { wx, wy, wz };
            if (role == kMissile && L->lt > 0.0)
            {
                const float dx = wx - L->lx, dy = wy - L->ly, dz = wz - L->lz;
                if (dx * dx + dy * dy + dz * dz <= kLingerRadius * kLingerRadius)
                {
                    L->lt = now;
                    ++g_nStaticDrop;
                    return;
                }
            }
            if (FireSpotStatic(L, wp, now))
            {
                ++g_nStaticDrop;
                return;
            }
        }
        if (!wasAlive)
            L->born = now;   // a new cast after the last one faded
        L->seen = now;
        L->sx += wx;
        L->sy += wy;
        L->sz += wz;
        ++L->sn;
        if (role == kMissile && (R.flags & kFireTrail))
        {
            L->fx += wx;
            L->fy += wy;
            L->fz += wz;
            ++L->fn;
        }
        if (R.flags & kCore)
        {
            L->csx += cx + cam[0];
            L->csy += cy + cam[1];
            L->csz += cz + cam[2];
            ++L->csn;
        }
        const float* px = L->csn > 0 ? &L->csx : &L->sx;
        const float* py = L->csn > 0 ? &L->csy : &L->sy;
        const float* pz = L->csn > 0 ? &L->csz : &L->sz;
        const float pn = static_cast<float>(L->csn > 0 ? L->csn : L->sn);
        L->pos[0] = *px / pn;
        L->pos[1] = *py / pn;
        L->pos[2] = *pz / pn;
        L->beam = false;
        if (g_cfg.spelllight.log)
        {
            static double lastPosLog = 0.0;
            if (now - lastPosLog > 0.5)
            {
                lastPosLog = now;
                float dp = -1.0f;
                if (havePlayer)
                {
                    const float dx = L->pos[0] - player[0], dy = L->pos[1] - player[1], dz = L->pos[2] - player[2];
                    dp = sqrtf(dx * dx + dy * dy + dz * dz);
                }
                Log("spelllight: %s %s light placed by %s: %d draws this frame (%d core), %.1f yd from the player",
                    S.name, roleName, L->csn > 0 ? "the bolt draw" : "the trail's leading end", L->sn, L->csn, dp);
            }
        }
    }
}

int SpellLightGather(const float cam[3], LampLight* out, int max)
{
    if (!g_cfg.master || !g_cfg.spelllight.enabled || !cam || !out || max <= 0)
        return 0;
    const float night = g_nightOn;   // v11: taken once a frame (SpellLightFrameBegin)
    if (night <= 0.0f)
        return 0;   // v8: night only
    const SpellLightSettings& sc = g_cfg.spelllight;
    const double now = Now();
    const float inten = sc.intensity * 0.01f;
    const float surf = sc.surface * 0.01f;
    const float reachScale = sc.reach * 0.01f;
    int n = 0;

    auto add = [&](const float p[3], const float col[3], const float scol[3], float reach) -> bool
    {
        if (n >= max)
            return false;
        LampLight& L = out[n++];
        L = LampLight();
        for (int c = 0; c < 3; ++c)
        {
            L.pos[c] = p[c] - cam[c];
            L.colour[c] = col[c];
            L.scolour[c] = scol[c];
        }
        L.dist = Len3(L.pos);
        L.reach = reach * reachScale;
        if (L.reach < 0.25f)
            L.reach = 0.25f;
        L.kind = 2;
        L.fire = false;
        L.fill = false;
        return true;
    };

    for (const Live& L : g_live)
    {
        if (!L.used || L.spell < 0 || L.spell >= kSpellCount)
            continue;
        const double age = now - L.seen;
        if (age >= kFadeOut)
            continue;
        const SpellDef& S = kSpells[L.spell];
        float fade = static_cast<float>(1.0 - age / kFadeOut);
        const float fin = static_cast<float>(std::min(1.0, std::max(0.0, (now - L.born) / kFadeIn)));
        fade *= fin * inten * night;
        const float share = L.role == kHand ? sc.hand : L.role == kMissile ? sc.missile : sc.beam;
        const float f = fade * share * 0.01f;
        if (f <= 0.0f)
            continue;

        if (L.beam)
        {
            const float dv[3] = { L.b[0] - L.a[0], L.b[1] - L.a[1], L.b[2] - L.a[2] };
            const float len = Len3(dv);
            int pts = 1 + static_cast<int>(len / kBeamStep);
            if (pts > kBeamPts)
                pts = kBeamPts;
            float col[3], scol[3];
            for (int c = 0; c < 3; ++c)
            {
                // A tenth of the hand / missile light: a beam places up to kBeamPts lights along its length
                // and their glows add up (v5 test: the beam was far too bright).
                col[c] = S.main[c] * 0.026f * f;
                scol[c] = S.main[c] * 0.095f * surf * f;
            }
            for (int i = 0; i < pts; ++i)
            {
                const float t = pts == 1 ? 0.5f : static_cast<float>(i) / static_cast<float>(pts - 1);
                const float p[3] = { L.a[0] + dv[0] * t, L.a[1] + dv[1] * t, L.a[2] + dv[2] * t };
                if (!add(p, col, scol, 2.8f))
                    break;
            }
        }
        else
        {
            // The hand / missile light is the same strength as one Drain Life beam light: 0.026 / 0.095 of the
            // spell colour (v6 used 0.26 / 0.95 and the owner's v6 test found it ten times too bright).
            float col[3], scol[3];
            for (int c = 0; c < 3; ++c)
            {
                col[c] = S.main[c] * 0.026f * f;
                scol[c] = S.main[c] * 0.095f * surf * f;
            }
            const float baseReach = L.role == kHand ? 3.0f : 3.4f;
            if (!add(L.pos, col, scol, baseReach))
                continue;
            for (int c = 0; c < 3; ++c)
            {
                col[c] = S.core[c] * 0.018f * f;
                scol[c] = S.core[c] * 0.055f * surf * f;
            }
            add(L.pos, col, scol, 1.3f);
        }
    }
    g_nGathered += static_cast<unsigned>(n);
    return n;
}

bool SpellLightActive()
{
    if (!g_cfg.master || !g_cfg.spelllight.enabled)
        return false;
    if (g_nightOn <= 0.0f)
        return false;   // v8: night only (lampglow.cpp then leaves the frame exactly as without this file)
    const double now = Now();
    for (const Live& L : g_live)
        if (L.used && now - L.seen < kFadeOut)
            return true;
    return false;
}

void SpellLightFrameBegin()
{
    ++g_frameNo;
    const double now = Now();
    const float night = NightOn();
    g_nightOn = night;
    g_watch = false;
    if (g_cfg.spelllight.enabled)
    {
        // v8: the night gate's changes, once each, in the log (hour and weight), so a test's log shows
        // whether the lights were on or off and why. v10: also logged at start (and when the clock is not
        // readable yet).
        static int lastNight = -1;
        const int on = night > 0.0f ? 1 : 0;
        if (on != lastNight)
        {
            float hour = -1.0f;
            if (!ClientHour(hour))
                Log("spelllight: night: no game clock yet (spell lights off)");
            else
                Log("spelllight: %s (hour %.2f, night weight %.2f)", on ? "night: spell lights on" : "day: spell lights off",
                    hour, night);
            lastNight = on;
        }
    }
    for (Live& L : g_live)
        if (L.used && (night <= 0.0f || (now - L.seen >= kFadeOut + 0.3 && !(L.lt > 0.0 && now - L.lt <= kLingerLife))))
            L.used = false;   // v13: a slot whose lingering fire is still burning keeps its linger spot

    // v13: the fire-trail missile light's motion: last frame's accepted fire draws (fx/fy/fz, fn) were
    // averaged in SpellLightNoteDraw. While the missile flies that mean moves and the anchor follows it;
    // when it stays within kStillRadius of the anchor for kStillAfter seconds the fire is a lingering one
    // (the fireball's impact burst at the target): the anchor becomes a linger spot and its draws are
    // dropped (SpellLightNoteDraw), so the light fades at the impact instead of sticking there.
    if (g_cfg.spelllight.enabled)
    {
        for (Live& L : g_live)
        {
            if (!L.used)
                continue;
            if (L.fn > 0)
            {
                const float mx = L.fx / L.fn, my = L.fy / L.fn, mz = L.fz / L.fn;
                L.fx = L.fy = L.fz = 0.0f;
                L.fn = 0;
                if (L.at > 0.0)
                {
                    const float dx = mx - L.ax, dy = my - L.ay, dz = mz - L.az;
                    if (dx * dx + dy * dy + dz * dz <= kStillRadius * kStillRadius)
                    {
                        if (L.lt <= 0.0 && now - L.at >= kStillAfter)
                        {
                            L.lt = now;
                            L.lx = L.ax;
                            L.ly = L.ay;
                            L.lz = L.az;
                            if (g_cfg.spelllight.log)
                                Log("spelllight: %s %s fire stays put for %.2f s: a lingering fire (impact burst), its draws near the spot are dropped",
                                    kSpells[L.spell].name, L.role == kMissile ? "missile" : "hand", now - L.at);
                        }
                    }
                    else
                    {
                        L.ax = mx;
                        L.ay = my;
                        L.az = mz;
                        L.at = now;
                    }
                }
                else
                {
                    L.ax = mx;
                    L.ay = my;
                    L.az = mz;
                    L.at = now;
                }
            }
            if (L.lt > 0.0 && now - L.lt > kLingerLife)
            {
                L.lt = 0.0;
                L.at = 0.0;
            }
            if (L.at > 0.0 && now - L.seen > 1.0)
                L.at = 0.0;   // the slot has been dark for a second: forget the anchor
        }
    }

    // v11: the per-draw hook's gate, once a frame: at night, while the player is casting or channeling a spell
    // we know (comfyCast, with the kCastGrace after the client clears it) or a light is still alive. CastSpell
    // is called every frame so the cast state is logged even by day. Idle: no draw is inspected.
    if (g_cfg.spelllight.enabled)
    {
        const int cs = CastSpell();
        bool live = false;
        for (const Live& L : g_live)
            if (L.used && now - L.seen < kFadeOut + 0.3)
                live = true;
        g_watch = night > 0.0f && ((cs >= 0 && cs < kSpellCount) || cs == kChannelWarlock || live);
    }

    // Every 30 s: what the last 30 s saw. Counters are then cleared.
    static double lastStats = 0.0;
    if (lastStats <= 0.0)
        lastStats = now;
    if (now - lastStats >= 30.0)
    {
        lastStats = now;
        unsigned ts[6] = {};
        double tms = 0.0;
        SpellTexStats(ts, &tms);
        int live = 0;
        for (const Live& L : g_live)
            if (L.used && now - L.seen < kFadeOut)
                ++live;
        if (g_nGate || g_nAdd || g_nMatched || g_nGathered)
        {
            // v8: every spell that matched in the window, by name: "Fireball h 3 m 7; Drain Life b 12".
            std::string by;
            char one[96];
            for (int i = 0; i < kSpellCount; ++i)
            {
                const unsigned h = g_nRole[i][kHand], m = g_nRole[i][kMissile], b = g_nRole[i][kBeam];
                if (!h && !m && !b)
                    continue;
                snprintf(one, sizeof(one), "%s%s h %u m %u b %u", by.empty() ? "" : "; ", kSpells[i].name, h, m, b);
                by += one;
            }
            Log("spelllight: 30 s: %u draws, %u additive; tex calls %u hits %u locks %u fails %u skips %u (%.2f ms); "
                "vb %u geo hits %u lock fails %u; tex none %u not-spell %u deferred %u; matched %u (%s), read fails %u, flag rejects "
                "%u, static drops %u, camera fails %u, no slot %u; live lights %d, gathered %u",
                g_nGate, g_nAdd, ts[0], ts[1], ts[2], ts[3], ts[4], tms, g_nVbHash, g_nGeoFound, SpellAboveVbLockFails(), g_nNoTex,
                g_nTexNeg1, g_nTexNeg2, g_nMatched, by.c_str(), g_nPtsFail, g_nNearFail, g_nStaticDrop, g_nCamFail, g_nNoSlot, live,
                g_nGathered);
        }
        g_nGate = g_nAdd = g_nTexNeg1 = g_nTexNeg2 = g_nNoTex = g_nVbHash = g_nGeoFound = 0;
        g_nMatched = g_nPtsFail = g_nCamFail = g_nNearFail = g_nNoSlot = g_nGathered = g_nStaticDrop = 0;
        for (auto& row : g_nRole)
            for (unsigned& r : row)
                r = 0;
        g_diagWin = 0;
    }
}

void SpellLightReset()
{
    for (Live& L : g_live)
        L = Live();
    for (bool& b : g_ruleLogged)
        b = false;
    g_tablesReady = false;
    g_watch = false;
    g_nightOn = 0.0f;
    g_diagSeen.clear();
    g_diagLogged = 0;
    g_diagWin = 0;
    g_nGate = g_nAdd = g_nTexNeg1 = g_nTexNeg2 = g_nNoTex = g_nVbHash = g_nGeoFound = 0;
    g_nMatched = g_nPtsFail = g_nCamFail = g_nNearFail = g_nNoSlot = g_nGathered = g_nStaticDrop = 0;
    for (auto& row : g_nRole)
        for (unsigned& r : row)
            r = 0;
}
