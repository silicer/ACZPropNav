# MSL_PN — unified closed-form Euler PN for plain MSL and special weapons

Two hooks, one closed-form Euler steering core. Both weapon families run the same
`msl_steer.h::ComputePn` true-λ̇ rate law coupled with the exact closed-form inverse of
`FUN_140202FA0`:

* **Plain MSL** (`FUN_14013ECA0` @ `exe+0x13ECA0`, Option A pre/post hook): before the
  vanilla body runs, writes the PN `(pitch, yaw, 0)` attitude directly to `slot+0x10`
  and swaps `slot+0x30` to a per-slot shadow record (`startAng=0, lead=0`); lets vanilla
  integrate position/velocity, emit smoke trails, and check range-kill natively; then
  post-call restores `slot+0x30` and sets `slot+0x47 |= 1` + `targetPart+0x1FC |= 0x04000000`.
* **Special weapons** (`FUN_140090A60` @ `exe+0x90A60`, entry hook): intercepts the shared
  SPW Euler steering routine called by QAAM/SAAM/XLAA/XMAA/XAGM/LASM/SOD, identifies the
  weapon via caller return address (plus controller vtable at `ctrl+0x00` for the shared
  XMAA/XLAA tick), resolves raw target position + decoy (avoiding vanilla double-lead),
  writes `(pitch, yaw, 0)` directly to `slot+0x10`, and skips the original body before
  the caller's velocity integrator runs.

Status: **unified architecture implemented, offline-green** (pending next in-game
verification run). `./build.sh test`: **`pnsim` 86 assertions**, plus `initest` /
`memtest` / `hooktest` (10 suites) / `hwwatchtest` / `smoke` (Windows PE binaries).

Files: `src/pn/msl_pn.h`, `src/pn/msl_pn.cpp` (both hooks + shared Euler steering +
target-velocity cache + logging), `src/pn/msl_steer.h` (pure Euler/PN math unit-tested
by `pnsim`), wiring in `src/core/patcher.cpp` (`Start` / `Tick` / `Shutdown`),
prologue/call-site/ABI tests `hooktest` Test8–Test10, math tests `pnsim` (i1)–(k18d).

## Why this target

The hardware read-watch probe (`[runtime] HwWatch = 1`, see `docs/HANDOFF.md` §6) showed that
`FUN_14013ECA0` (**RVA `0x13ECA0`**) reads the live `.wpb` record
`P = *(node+0x28)` every frame: `P+0x2C` (lead) 88 times at
`exe+0x13EFA2` (`vmovss xmm0,[rax+0x2c]`, `rax = P`), plus `P+0x4A`
(startAng) and `P+0x14` (range). Static verification (re-msl) then pinned the
function's data model:

| fact | value |
| --- | --- |
| `ctrl` (rcx) | **world-level weapon manager** = `world+0x6A130` (one call per frame, not per aircraft) |
| call site | `0x1415DD` in `FUN_140141590`, gated by `[world+0xA8790] & 0x10000000` |
| live-slot mask | `u32` at `ctrl+0x6E8` |
| slot | `ctrl+0x158 + i*0x58`, `i = 0..15` |
| `slot+0x00` | position vec4 (`+0x0C` w = 1.0f) — **the integrator adds the displacement here** |
| `slot+0x10` | quaternion (orientation; not written by this mod) |
| `slot+0x20` | per-frame displacement vec4 — **output cache, recomputed every frame** |
| `slot+0x30` | `qword` → `P` (the `.wpb` record; `P-0x10 u32 data_off == 0x10`, `P+0x48 u8 type == 2`) |
| `slot+0x38` / `+0x3C` | traveled distance / turn accumulator |
| `slot+0x40` | `u16` trail handle |
| `slot+0x42/+0x43` | target (obj, part) indices, `0xFF` = none |
| `slot+0x44/+0x45` | owner (obj, part) indices — per-aircraft identity |
| `ctrl+0x6EC` | constant `60` (game FPS) |
| lead units | `P+0x2C` is in **degrees**; vanilla per-frame clamp ≈ `lead*π/180/60` |

Because the game integrates velocity and position from `slot+0x10` every frame (`M =
FUN_140202FA0(slot+0x10)`, `vel = -speed * Row2(M)`), writing `slot+0x10` pre-update
with a shadow `.wpb` record (`startAng=0, lead=0`) lets the engine compute the exact
PN trajectory, smoke trail, and collision sweep cleanly without position rollback or
runtime calibration.

## Mechanism

* **Plain-MSL Hook**: `exe+0x13ECA0` entry, 15 stolen bytes
  `48 8B C4 | 48 89 58 08 | 48 89 70 18 | 48 89 78 20` (mov rax,rsp + three
  home-space spills; instruction boundary at `0x13ECAF`, no RIP-relative operand).
  Byte-verified before every install attempt; `hooktest` Test8/Test9 pin it offline.
* **SPW Hook**: `exe+0x90A60` entry, 15 stolen bytes
  `48 8B C4 | 48 89 58 08 | 48 89 70 10 | 48 89 78 18` (`mov rax, rsp` + three spills,
  boundary `0x90A6F`, no RIP-relative operand). Verified offline by `hooktest` Test8–Test10.
* **Deferred install** in `msl_pn::Tick` (200 ms retry until SteamStub has
  decrypted `.text`, 60 s cap; the game is untouched if it never matches).
* **Plain-MSL Pre/Post Pass** (`MslPnDetour(void* ctrl)`):
  1. `owner = slot+0x44` (`0xFF` → skip); player iff `owner == *(u8)(base+0x3409F2)`.
  2. `FS = [player]` / `[enemy]` `msl` block (`HomingForesightAmount` present; explicit `0`
     arms rate-limited pure pursuit).
  3. `tObj/tPart = slot+0x42/+0x43` (`0xFF` → skip); resolve `objArray[tObj] -> +0x110`
     parts `+ 0x520*tPart + 0x258`. Also check ECM lock-break (`(part+0x1F8) & 0x08` within
     3000 m) and decoys (`IsDecoyCloser` mirroring `0x907E0`); leave those slots to vanilla.
  4. Target velocity = per-frame finite difference on `(tObj<<8)|tPart` (64-entry LRU).
  5. Read `slot+0x10` Euler → `EulerToFwd`, read `slot+0x3C` → `PredictMslNextSpeed`.
  6. Run `msl_steer::ComputePn` (`N = PnGain`) and `InSeekerCone`. Unless `DryRun=1` or
     inside `TerminalZone * 5.12`: swap `slot+0x30` to `g_shadowP[i] + 0x10`
     (`startAng=0, lead=0.0f`), and when `inCone`, write `FwdToEuler(dirNew, prevYaw)`
     to `slot+0x10`.
  7. Call original `FUN_14013ECA0(ctrl)` natively.
  8. Post-call: restore `slot+0x30 = origP` and set `slot+0x47 |= 0x01` +
     `targetPart+0x1FC |= 0x04000000` (RWR alert) when live and `inCone`.
* **Guards**: hook only when `GuidanceOverride = 1`, at least one model
  declares `HomingForesightAmount`, and neither `Probe=1` nor `HwWatch=1` is active.
  `DryRun=1` computes and logs without modifying flight paths.

## INI mapping

| INI key | plain MSL | special weapons (§10) |
| --- | --- | --- |
| `[player]` / `[enemy]` `HomingForesightAmount` | per-side `msl` PN blend: `0` = pure pursuit, `1` = full PN (`N = PnGain`), blank = vanilla. | per-side, per-weapon (`qaam`, `saam`, `xlaa`/`laam`, `xmaa`/`4aam`/`6aam`/`2aam`, `xagm`, `lasm`); blank = vanilla. |
| `MaxRotationAngle` | per-frame turn limit; blank ⇒ 180 °/s. | per-frame turn limit; blank ⇒ 180 °/s. |
| `[runtime] GuidanceOverride` | master switch (0 = no PN at all) — both paths | same |
| `[runtime] DryRun` | log-only mode | same |
| `MaxHomingAngle` | seeker cone HALF-angle in degrees (`>= 180` / `360` = full sphere), blank ⇒ vanilla `P+0x4A` (`startAng`). | same, blank ⇒ vanilla `arg5` (`startAngDeg`). |
| `LifeTime`, `LockonRange` | **not wired** — vanilla range/lifetime kill and HUD lock ring apply unchanged. | same |

## Logging (`ACZPropNav.key.log`, all `MSLPN:` prefixed)

> Levels: startup/hook lines and the "called too fast" warning are `Info()` (`LogLevel = 1`).
> 2 s summaries, `steer[...]` detail lines, and the watchdog notice are `Key()` (`LogLevel = 2`).
> `LogLevel = 0` disables logging.

* one init line listing armed paths (`msl`, `spw`), RVAs, and `[player]`/`[enemy]` amounts;
* every 2 s: `mslCalls / mslSlots / mslApplied / spwCalls / spwApplied / spwSkipped / spwUnk / player / enemy / computed / badTarget / noTarget / objCountByte / badGeom / writeFail / terminal / outOfCone / pn / lambda / frame / maxCorr / dryRun`;
* up to 16 `MSLPN: steer[msl|qaam|saam|xlaa|xmaa|xagm|lasm]` detail lines;
* watchdog notice if `FUN_14013ECA0` is not entered for >5 s while in menu/pause;
* `MSLPN: HOOK exe+0x13ECA0 (plain-MSL) installed …` and `MSLPN: HOOK exe+0x90A60 (SPW) installed …` at `Info()`.

## Verification recipe (one in-game run)

1. Edit `ACZero\ACZPropNav.ini` and set, in `[runtime]`:
   `GuidanceOverride = 1`, `DryRun = 0`, `Probe = 0`, `RingSurvey = 0`.
   Add `LogLevel = 2` so the 2 s summaries and the correction detail lines are
   actually written (the default `LogLevel = 1` is quiet on purpose).
   (This used to be one click on `enable_pn.cmd`; that script has since been removed.)
2. Fire plain MSL at a crossing (fast lateral) target: the flight path should lead
   the target instead of tail-chasing. Compare with `HomingForesightAmount = 0`
   (vanilla) in the same geometry.
3. `ACZPropNav.key.log` must show `MSLPN: HOOK …`, periodic summaries with
   `computed`/`applied` increasing while a missile flies, and detail lines with a
   non-zero `theta`/`vNew` = the applied correction.
4. If `applied` stays 0: check `badTarget`/`badGeom`/`writeFail` in the summaries
   (the summary counts separate "no target", "geometry rejected" and "write
   failed").

## Closed-form Euler kinematics (supersedes Step 1B calibration & `0x90510` hack)

Static disassembly of `FUN_140202FA0`, `FUN_1402036D0`, `FUN_14013ECA0`, and
`FUN_140090A60` established the exact matrix/Euler convention directly:

* `FUN_140202FA0(out_mat16, euler4)` computes row-major `M = Rz(roll) * Rx(pitch) * Ry(yaw)`
  (row-vector convention `v_world = v_local * M`).
* Both plain MSL (`0x13ECA0`) and special weapons (`0x90510` / `0x90FF0` / `0x9D260`)
  integrate position/velocity along **`-Row2(M)`**:
  ```
  fwd = -Row2(M) = (-cos(pitch)*sin(yaw), sin(pitch), -cos(pitch)*cos(yaw))
  ```
  which is completely **independent of `roll`**.
* Its exact closed-form inverse (with `roll = 0.0f` and pole clamp `±(pi/2 - 1e-4)`):
  ```
  pitch = clamp(asin(clamp(d.y, -1, 1)), -1.5706963f, +1.5706963f)
  yaw   = (d.x^2 + d.z^2 > 1e-10) ? atan2(-d.x, -d.z) : prevYaw
  roll  = 0.0f
  ```
  Wait-free, zero runtime game helper calls, zero calibration failure risk, verified in
  `pnsim` `(e1)–(e7)` across all octants and vertical climbs/dives.

The legacy Step 1B calibration (`CalibAttempt`/`EvaluateCalib`/`FUN_1402036D0`),
`SlotCacheEntry::dir`, post-hoc position rollback (`p + (vNew - vGame)`), and the
`exe+0x90510` post-integrator velocity hack (`IsMissileSlot` / `OnMissileSlotUpdated`)
have all been removed.

## STEP 2 — true lambda-dot PN (replaces the lead-pursuit math)

`HomingForesightAmount` is now a **blend between pure pursuit and true
proportional navigation**, not a lead fraction.  The math lives in
`src/pn/msl_steer.h::ComputePn` (pure, unit-tested by `pnsim` (k1)–(k12)):

```
R = target - p ; r = |R| ; speed = |v| ; uV = v/speed ; Vr = targetVel - v
rmin = max(2 * speed, 25) ; r2 = max(r*r, rmin*rmin)      // soft singularity guard
lambdaDot = Cross(R, Vr) / r2                            // LOS rate (rad/frame)
omegaPN   = N * lambdaDot                                // N = PnGain (default 4)
uR  = R/r ; thetaP = angle(uV -> uR)                     // one-frame pursuit demand
a   = clamp(HomingForesightAmount, 0, 1)
dtGame   = 1 / gameFps        // fps = *(u32*)(ctrl+0x6EC), 60 in this build
thetaMax = MaxRotationAngle * dtGame

// endpoint A: pure pursuit, clamped to the per-frame budget
dirPursuit = rotate(uV, normalize(uV x uR), min(thetaP, thetaMax))

// endpoint B: proportional navigation, clamped to the same budget
dirPN      = rotate(uV, normalize(N * lambdaDot), min(|N*lambdaDot|, thetaMax))

// blend along the great circle between the two resulting directions
span = angle(dirPursuit, dirPN)
dir  = RotateTowards(dirPursuit, dirPN, a * span)
vNew = normalize(dir) * speed
```

> **Do not blend the rotation-rate vectors, and do not merely compose the two
> rotations.** Both were tried here and both are wrong.
>
> 1. `omegaCmd = omegaP*(1-a) + omegaPN*a` averages two *vectors* that are usually
>    not collinear: over a 44,655-geometry grid the angle between the pursuit axis
>    (`uV × uR`) and the PN axis (`R × Vr`) has p50 ≈ 45° and exceeds 120° in ~5% of
>    cases. Opposing vectors nearly cancel, so a mid `amount` commanded *less* turn
>    than either endpoint — at bearing 5° / target heading 285° / R=500 m /
>    Vt=750 m/s, `amount=0.5` turned **0.012°/frame** while both `amount=0` and
>    `amount=1` turned 3.0°/frame. The shipped INI uses `amount=0.7`, i.e. real
>    gameplay sat on the broken part of that curve.
> 2. Composing the two partial rotations in sequence fixes the instantaneous sum but
>    not the disagreement underneath: when the laws pull opposite ways the missile
>    rotates out and straight back, so the **net** swept angle is still ~0 (measured:
>    `amount=0.5` still gave 0).
>
> Interpolating the two *resulting directions* is well defined for any pair: a
> great-circle interpolation always lands between them, endpoints stay exact, and the
> result is monotone in `amount`. Each endpoint is individually clamped to `thetaMax`,
> so their mutual span is ≤ 2·`thetaMax` and every point on it is a legal frame.
> `pnsim` (k11b1–k11b3) pins all three invariants.
>
> Note this means that in a geometry where the two laws genuinely oppose, a middle
> `amount` can legitimately command a *smaller net turn* than either endpoint — the
> heading is a real compromise between them, not an artefact.

> **Frame time comes from the engine, never from the displacement.** The slot positions
> are in the game's own position units, NOT metres: 1 m == 5.12 units (proven by the
> range kill at `0x1402D46B0` = 5.1199999, and a live run logs `|v| ≈ 60.4` units/frame
> ≈ 11.8 m/frame ≈ 707 m/s at 60 fps). An earlier version derived `dt = |v| / speedMps`,
> mixing those units: it produced 0.060 s, saturated the old `[1/240, 1/20]` clamp at
> 0.05 s, and inflated the per-frame turn budget **3x** — a 90 °/s setting behaved like
> 270 °/s (the log printed `limit=4.50deg` where 1.50 is correct). Using `1/fps` is both
> correct and exactly the vanilla convention (`maxTurn = lead_deg·π/180 / fps`).
> Pinned by `pnsim` (k11a1)/(k11a2).

* `amount = 0` ⇒ pure pursuit (the command points at the target's current
  position — the vanilla-like chase).
* `amount = 1` ⇒ full PN with `N = 4` (the classic navigation constant; the
  collision course produces `lambdaDot = 0` and therefore no turn).
* `amount` in between blends the two rotation-rate demands, so an existing INI
  value (ships `[player] msl = 0.7`) becomes "70 % PN, 30 % pursuit".

**Why the Step-1 terminal hardcodes are gone.** The old code tapered a
lead-pursuit aim point over 250 m…1200 m (`taperRange`), tapered by `tGo`
(`taperTgo`) and dropped the lead entirely when the target was behind the missile
within 1500 m.  All three were heuristics compensating for "aim at a lead point"
geometry; true PN is scale-free, so they are deleted.  The only remaining
close-range handling is the `rmin` singularity guard: it clamps `r²` to
`max(2 frames of travel, 25 m)²`, which keeps `lambdaDot` finite and the commanded
turn bounded as `r → 0`.  The amount EMA smoothing (0.7/0.3) and the
target-velocity clamp + 0.6/0.4 low-pass are unchanged.

**Orientation calibration fix.** The Step-1B calibration ran once, on the first
correction; if that correction was only ~0.6° all four rotvec-variant scores were
indistinguishable and orientation was disabled for the whole run.  It now:

* only attempts when `angle(heading, d) > 0.02 rad` (≈1.15°) and the step is sane,
* retries every frame for up to 60 attempts or 6 s (counting the skipped
  tiny-angle frames separately),
* logs the six matrix-axis dots and the four variant scores with full precision
  (`%.9g`), plus the raw heading/desired vectors, and only then decides `ok=0`,
* keeps orientation disabled (position steering unaffected) if it still cannot
  resolve the convention.

New summary fields: `pn=<computed corrections> lambda=<mean>/<max> mrad/f`
(mean/max |lambdaDot| per 2 s window) next to the existing `orient=`/`orientFail=`
counters.  The per-correction detail line now prints `amount, N=4, |R|,
|lambda|, turn, limit, pursuit/pn component magnitudes, |v|, vNew`.

## Limitations / residual risks

* **Uniform steering and speed:** Because both plain MSL and SPW now write Euler attitude
  (`slot+0x10..0x18`) directly and never roll back position, missile turn authority,
  smooth visual attitude, smoke trails, and collision sweeps stay consistent across the
  entire flight. Only `MaxRotationAngle` (default `180 °/s`) bounds the commanded turn
  rate per frame.
* **Frame detection** relies on a >3 ms wall-clock gap between ticks (`frameId`) so all
  MSL and SPW slots ticking within one game frame share the same target-velocity EMA.
* **Hook install can fail** (different game build / engine refusal): the mod then logs it
  and missiles keep vanilla guidance cleanly.
* `LifeTime` / `LockonRange` remain untouched on the PN path (the optional `[vanilla]`
  static patch path still handles those when explicitly opted in).

## §10. The special-weapon path (`exe+0x90A60`)

Special weapons share one Euler steering routine, `FUN_140090A60` (`exe+0x90A60`),
called by each class after it computes its vanilla aim point and sets the RWR alert bit:

| fact | value |
| --- | --- |
| hook | entry `exe+0x90A60`, 15 stolen bytes `48 8B C4 \| 48 89 58 08 \| 48 89 70 10 \| 48 89 78 18` |
| signature | `void SteerSpw(void* slot, const float* aimPoint, float fps, float turnRate, float startAng)` |
| callers (`ret RVA`) | QAAM `0x9F4CD`, SAAM `0x9ED3C`, XMAA/XLAA `0x9E3DC` (split by vtable `0x2AF308`/`0x2AF560`), XAGM `0x9160F`, LASM `0x9D118`, SOD `0x9B417` |
| slot array | `ctrl+0x80 + i*0x68` (16 slots; LASM stride `0x78`), live mask `u32` at `ctrl+0x5C` |
| slot offsets read/written | `+0x00` pos, `+0x10..+0x18` **Euler attitude (written)**, `+0x20` velocity (speed magnitude = `\|vel\|`), `+0x50` ownerObj, `+0x52/+0x53` target `(obj, part)` |

**Mechanism (`SpwSteerDetour`).**

1. **Classifies the weapon** from `_ReturnAddress() - exeBase` (and walks `slot - (0x80 +
   i*0x68)` checking controller vtable `0x2AF560` vs `0x2AF308` + live mask `ctrl+0x5C` for
   the shared `0x9E3DC` caller). `SOD` (`0x9B417`) and unknown callers pass through to the
   original `0x90A60`.
2. **Resolves side & config:** `isPlayer = (slot+0x50 == *(u8*)(base+0x3409F2))`, looks up
   the matching weapon key (`qaam`, `saam`, `xlaa`/`laam`, `xmaa`/`4aam`/`6aam`/`2aam`,
   `xagm`, `lasm`) on `[player]` or `[enemy]`. Blank `HomingForesightAmount` passes through
   to vanilla.
3. **Handles special cases cleanly:**
   * **LASM sea-skimming cruise:** when target distance squared `>= 1048575.0f` (`>= 200 m`),
     passes through to vanilla waypoint flight; PN engages below 200 m terminal dive.
   * **Decoy (`FUN_1400907E0`):** when `IsDecoyCloser` sees an active decoy closer than the
     real target (`part+0x1F0 & 0x100`, `part+0x360->+0x5E0`), passes through so vanilla
     `0x90A60` tracks the decoy point in `aimPoint`.
   * **No double-lead:** reads the raw un-leaded `targetPart+0x258` position rather than
     the pre-shifted `aimPoint` stack buffer.
4. **Runs `SteerEulerSlot` & skips original body:** writes `(pitch, yaw, 0)` to
   `slot+0x10` when inside `MaxHomingAngle` (blank defaults to vanilla `arg5`), then
   returns so the caller's own velocity integrator (`0x90510` / `0x90FF0` / `0x9D260`)
   executes with the PN attitude. Out-of-cone returns without calling `0x90A60` (honoring
   configured `MaxHomingAngle`); `DryRun=1` and `TerminalZone` pass through to vanilla.

**Logging.** `MSLPN: HOOK exe+0x90A60 (SPW) installed …` once at `Info()`, plus unified
`spwCalls`, `spwApplied`, `spwSkipped`, `spwUnk`, and `steer[qaam|saam|xlaa|xmaa|xagm|lasm]`
telemetry drained in `Tick()`.

*(Legacy `exe+0x90510` velocity-integrator hook, `IsMissileSlot`, `OnMissileSlotUpdated`,
and runtime Step 1B calibration were removed in the unified Euler PN refactor.)*
