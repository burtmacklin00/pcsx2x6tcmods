// SPDX-FileCopyrightText: 2026 TimeCrisis3-Native contributors, PCSX2x6 TC mods (NF)
// SPDX-License-Identifier: GPL-3.0+
//
// Time Crisis 3 two-cabinet link for two emulator copies on one PC.
// Ported from the TimeCrisis3-Native "cabinet" bridge (GPL-3.0-or-later)
// and changed to use a localhost UDP socket so it works on Windows.
//
// It is completely off unless the environment variable TC_LINK_ROLE is set
// to "left" or "right" when the emulator starts, so every other game and the
// normal single-player setup behave exactly as before.

#pragma once

#include <atomic>
#include "common/Pcsx2Types.h"

#include <string>

using CabinetLinkHLE = int (*)();

// Returns a replacement for an IOP import when the link is on, else nullptr.
CabinetLinkHLE CabinetLink_ImportHLE(const std::string& library, u16 index);
void CabinetLink_RegisterExports(u32 table);
void CabinetLink_ReleaseExports(u32 table);

// True once the game has loaded: this copy's intro movie has started, or the other
// linked copy on this PC reported that its intro movie started (the 2P cabinet with
// attract sound off shows no movie of its own). Used by fast boot and auto link start.
bool CabinetLink_GameLoaded();

// True once BOTH linked cabinets are in their attract mode and can take a start: the right
// (2P) cabinet's own intro movie has started (it reaches attract last, in step with the
// left one) and this copy has seen a movie too. Used by the auto link start.
bool CabinetLink_BothReady();

// AN986 link adapter (TC4, Cobra): older USB drivers only bind a device that
// connects after its driver has loaded. If the game's AN986 driver loaded but
// never talked to the adapter, the adapter is unplugged and plugged back in.
void AN986Link_DriverRegistered();
void AN986Link_FrameTick();
bool AN986Link_HasTraffic();

// Called once by each linked copy when its fast boot ends: waits (a few seconds at most)
// until the other copy has also finished loading, so both games start their intro together.
void CabinetLink_StartTogether();
void CabinetLink_SingleLoaded();

// Hook of the Reaper outputs for the linked copies (game names end in _2p). The left copy
// serves HOTR on 127.0.0.1:8000; the right copy's events arrive there as P2_ signals.
void LinkOutputs_Start(const std::string& game);
void LinkOutputs_Stop();
void LinkOutputs_Tick();
void LinkOutputs_JvsOutput(unsigned int byteIndex, unsigned int value);

// Boot lockstep: called every frame of the fast boot; holds this copy while it is ahead.
void CabinetLink_BootSync(u32 frame);
void CabinetLink_BootSyncDone();
void LinkOutputs_Trigger(bool down);
// Cobra: a shot at the "YES, have card" side of the card question puts this player's card in the
// reader, so the gun alone is enough (the card key still works). Called with this copy's trigger.
void TcCard_Trigger(bool down);

// Optional TC4 low latency mode (TC_LOW_LATENCY=1). Off by default; does nothing unless enabled.
void TC4LowLatency_Tick();
void TC4LowLatency_NoteSent(u16 x, u16 y);
bool ACJV_LateGunSample(bool* trigger, bool* pedal, bool* offscreen, u16* x, u16* y);

// Optional Vampire Night low latency mode: a hook the EE recompiler calls when the game enters one routine.
// Entry addresses of game routines the EE recompiler calls a hook for (none in the normal case).
constexpr u32 TC_EE_HOOK_MAX = 12;
extern u32 g_tc_ee_hooks[TC_EE_HOOK_MAX];
extern u32 g_tc_ee_hook_count;
void* TcEeHookThunk(u32 slot);
void TcLowLatency_GameStart(const char* gameid);
// True while Time Crisis 4's game camera is in its 16:9 view and the flat (HUD) pictures should be
// kept at their own shape and moved to the screen edges by the renderer. Read on the GS thread.
extern std::atomic<bool> g_tc4_wide_hud;
extern std::atomic<bool> g_tc4_chapter_skip; // start-chapter option: the prologue is being run through unseen
extern std::atomic<int> g_tc4_hud_mode; // 0 = the PC port's full handling, 1 = the simpler keep-shape rule (compare key)
// Counters the renderer side uses to notice a new view or a stale one: the frame number, the frame
// the wide camera was last applied, and a number that changes each time the wide view goes on or off.
// g_tc4_wide_req is true for the whole session when Time Crisis 4 runs with the wide view asked for.
extern std::atomic<u64> g_tc4_tick, g_tc4_cam_frame, g_tc4_epoch;
extern std::atomic<bool> g_tc4_wide_req;
extern std::atomic<bool> g_tc_hd_hud; // HD HUD: flat 2D pictures are drawn from enlarged copies (true 16:9 views)
extern std::atomic<bool> g_tc3_wide;
// Cobra true 16:9 check-up: when and where the last shot was fired (gun position 0..1 across the picture),
// so the renderer can list what the game draws right after it. g_cbr_probe is on only in Cobra's wide view.
extern std::atomic<bool> g_cbr_probe;
extern std::atomic<bool> g_cbr_wide_req; // Cobra was started with the wide view asked for (whole session)
extern std::atomic<bool> g_tc3_field_fix; // Time Crisis 3 option: steadier picture
extern std::atomic<u64> g_cbr_shot_tick;
extern std::atomic<float> g_cbr_shot_x, g_cbr_shot_y; // Time Crisis 3's true 16:9 view is on right now
// Gun tracker search (TC_GUN_SCAN=1): finds where the running game keeps the gun position, by
// comparing memory at six still gun positions. Called with player 1's position as a fraction of the picture.
void TcGunScan_Note(float dx, float dy);
void VnLate_NoteSent(u32 player, u16 x, u16 y);
bool ACJV_LateGunSampleVN(u32 player, bool* trigger, u16* x, u16* y);

// Optional extras, all off unless their environment variable is set by a launcher:
// TC_INF_AMMO, TC_INF_LIVES (Vampire Night), TC_PEDAL_REVERSE (TC4), TC_NEXT_WEAPON_KEY (TC4), TC4_CHAPTER (TC4, one copy), TC_VN_CHAPTER (Vampire Night, 1..6).
void TcMods_Tick();
extern std::atomic<bool> g_tc_vn_up; // Vampire Night: its first screens are being drawn (ends fast boot)
bool TcMods_PedalReversed();
