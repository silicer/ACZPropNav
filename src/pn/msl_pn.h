// ACZPropNav - unified closed-form Euler proportional navigation for both
// plain MSL (FUN_14013ECA0) and special weapons (FUN_140090A60).
//
// Both weapon families share one closed-form Euler kinematics model:
//   FUN_140202FA0 builds row-major M = Rz(roll) * Rx(pitch) * Ry(yaw), and
//   both paths advance the missile along `-Row2(M)` every frame, where
//   -Row2(M) = (-cos(pitch)*sin(yaw), sin(pitch), -cos(pitch)*cos(yaw)) is
//   independent of roll.
//
// Plain MSL (FUN_14013ECA0 @ RVA 0x13ECA0, Option A pre/post hook):
//   * Pre-hook reads slot+0x10 (Euler) and slot+0x3C (current speed), predicts
//     this frame's speed via PredictMslNextSpeed, computes true-PN with ComputePn,
//     writes the resulting (pitch, yaw, 0) into slot+0x10, and swaps slot+0x30
//     to a per-slot shadow record with startAng=0 and lead=0.0f.
//   * Original FUN_14013ECA0 runs natively: handles 0x13CED0, ECM lock-break,
//     decoy handling, skips vanilla steering (shadow startAng=0, lead=0),
//     accelerates speed, integrates position/velocity from slot+0x10, emits the
//     smoke trail at the exact PN position, and checks range-kill.
//   * Post-hook restores slot+0x30 to the original .wpb record and sets
//     slot+0x47 |= 1 and targetPart+0x1FC |= 0x04000000 (RWR alert) when live
//     and inside the seeker cone.
//
// Special Weapons (FUN_140090A60 @ RVA 0x90A60, entry hook):
//   * Intercepts the shared SPW Euler steering routine called by QAAM, SAAM,
//     XMAA, XLAA, XAGM, LASM, and SOD.
//   * Identifies the weapon type via caller return address (and controller vtable
//     at ctrl+0x00 for the shared XMAA/XLAA tick), resolves raw target position +
//     decoy (avoiding vanilla pre-lead double-counting), runs ComputePn on the
//     slot's Euler attitude, writes (pitch, yaw, 0) to slot+0x10, and skips
//     the original body (passing through to original for unconfigured models,
//     SOD, LASM sea-skimming >200 m, decoys, DryRun, and TerminalZone).
#pragma once

#include <cstdint>

#include "core/config.h"

namespace acz {
namespace msl_pn {

// Verified entry prologues and caller RVAs against work/acz_copy.exe.unpacked.exe
// (checked offline by hooktest Test8/Test9).
constexpr uint32_t kRvaMslGuidance = 0x13ECA0;
constexpr uint8_t kMslPrologue[15] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48,
                                      0x89, 0x70, 0x18, 0x48, 0x89, 0x78, 0x20};

constexpr uint32_t kRvaSpwSteer = 0x90A60;
constexpr uint8_t kSpwPrologue[15] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48,
                                      0x89, 0x70, 0x10, 0x48, 0x89, 0x78, 0x18};

constexpr uint32_t kCallerQaam = 0x9F4CD;
constexpr uint32_t kCallerSaam = 0x9ED3C;
constexpr uint32_t kCallerXmaaXlaa = 0x9E3DC;
constexpr uint32_t kCallerXagm = 0x9160F;
constexpr uint32_t kCallerLasm = 0x9D118;
constexpr uint32_t kCallerSod = 0x9B417;

constexpr uint32_t kVtableXmaa = 0x2AF308;
constexpr uint32_t kVtableXlaa = 0x2AF560;

// True when GuidanceOverride=1, neither diagnostic probe (Probe=1 / HwWatch=1)
// owns this run, and at least one supported missile model has HomingForesightAmount.
bool Wanted(const Config& cfg);

// Arm the deferred hooks (FUN_14013ECA0 and/or FUN_140090A60) and log config.
// Called once from Patcher::Start; installation retries in Tick every 200 ms
// until SteamStub has decrypted .text (60 s cap).
void Configure(const Config& cfg, uintptr_t exeBase);

// Called from Patcher::Tick: deferred install, queued detail lines, watchdog,
// and 2 s telemetry summary. Never logs from inside a detour.
void Tick();

// Restore patched prologues cleanly (Patcher::Shutdown).
void Shutdown();

bool AnyHooked();
long long AppliedCount();
long long SkippedCount();

} // namespace msl_pn
} // namespace acz
