// ACZPropNav - unified closed-form Euler proportional navigation for both
// plain MSL (FUN_14013ECA0) and special weapons (FUN_140090A60).

#include "pn/msl_pn.h"

#include <cmath>
#include <cstdio>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "core/log.h"
#include "hook/hook.h"
#include "mem/mem.h"
#include "pn/msl_steer.h"

namespace acz {
namespace msl_pn {
namespace {

#if defined(_MSC_VER)
#define ACZ_NOINLINE __declspec(noinline)
#else
#define ACZ_NOINLINE __attribute__((noinline))
#endif

constexpr uint32_t kRvaWorldGlobal = 0x3409F8;  // *(void**) = world / mission control
constexpr uint32_t kRvaPlayerIdx = 0x3409F2;    // u8 player object index

enum class SpwKind : int {
    Qaam = 0,
    Saam = 1,
    Xlaa = 2,
    Xmaa = 3,
    Xagm = 4,
    Lasm = 5,
    Count = 6,
};

constexpr int kSpwCount = static_cast<int>(SpwKind::Count);

const char* WeaponLabel(int tag) {
    switch (tag) {
        case 0: return "msl";
        case 1: return "qaam";
        case 2: return "saam";
        case 3: return "xlaa";
        case 4: return "xmaa";
        case 5: return "xagm";
        case 6: return "lasm";
        default: return "spw";
    }
}

FieldSet CopyEnabledFieldSet(const FieldSet* fs) {
    if (fs == nullptr || !fs->homingForesightAmount.has_value()) return FieldSet();
    return *fs;
}

FieldSet ResolveSpwFieldSet(const Config& cfg, Side side, SpwKind kind) {
    const FieldSet* fs = nullptr;
    switch (kind) {
        case SpwKind::Qaam:
            fs = cfg.Resolve(side, "qaam");
            break;
        case SpwKind::Saam:
            fs = cfg.Resolve(side, "saam");
            break;
        case SpwKind::Xlaa:
            fs = cfg.Resolve(side, "xlaa");
            if (fs == nullptr || !fs->homingForesightAmount) fs = cfg.Resolve(side, "laam");
            break;
        case SpwKind::Xmaa:
            fs = cfg.Resolve(side, "xmaa");
            if (fs == nullptr || !fs->homingForesightAmount) fs = cfg.Resolve(side, "4aam");
            if (fs == nullptr || !fs->homingForesightAmount) fs = cfg.Resolve(side, "6aam");
            if (fs == nullptr || !fs->homingForesightAmount) fs = cfg.Resolve(side, "2aam");
            break;
        case SpwKind::Xagm:
            fs = cfg.Resolve(side, "xagm");
            break;
        case SpwKind::Lasm:
            fs = cfg.Resolve(side, "lasm");
            break;
        case SpwKind::Count:
            break;
    }
    return CopyEnabledFieldSet(fs);
}

double NowQpc() {
    LARGE_INTEGER f{}, c{};
    static double freq = 0.0;
    if (freq == 0.0) {
        ::QueryPerformanceFrequency(&f);
        freq = (f.QuadPart > 0) ? static_cast<double>(f.QuadPart) : 1.0;
    }
    ::QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / freq;
}

inline LONG FBits(float f) {
    LONG out = 0;
    std::memcpy(&out, &f, 4);
    return out;
}

inline float BitsF(LONG v) {
    float out = 0.f;
    std::memcpy(&out, &v, 4);
    return out;
}

// ---- state shared between Patcher (Tick) and game thread (detours) ---------
struct TargetCacheEntry {
    uint32_t key = 0xFFFFFFFFu;  // (tObj << 8) | tPart
    uint32_t lastFrame = 0;      // frame this entry was last used (LRU eviction)
    msl_steer::TargetVelState velState;
};
constexpr int kTargetCache = 64;

struct Detail {
    volatile LONG ready = 0;
    volatile LONG logged = 0;
    volatile LONG tag = 0;
    volatile LONG tObj = 0;
    volatile LONG tPart = 0;
    volatile LONG amountBits = 0;
    volatile LONG rangeBits = 0;
    volatile LONG thetaBits = 0;
    volatile LONG thetaMaxBits = 0;
    volatile LONG speedBits = 0;
    volatile LONG vn0 = 0, vn1 = 0, vn2 = 0;
    volatile LONG lambdaBits = 0;   // |lambdaDot| rad/frame
    volatile LONG omegaPnBits = 0;  // N * |lambdaDot|
    volatile LONG omegaPBits = 0;   // one-frame pure-pursuit demand
    volatile LONG turnBits = 0;     // applied turn (rad)
};
constexpr int kDetails = 16;

struct TgtDebug {
    volatile LONG ready = 0;
    volatile LONG logged = 0;
    volatile LONG tObj = 0, tPart = 0, partFlags = 0;
    volatile LONG px = 0, py = 0, pz = 0;
    volatile LONG tx = 0, ty = 0, tz = 0;
};
constexpr int kTgtDebug = 8;

struct State {
    bool wanted = false;
    bool mslWanted = false;
    bool spwWanted = false;
    bool mslHooked = false;
    bool spwHooked = false;
    bool gaveUp = false;
    bool dryRun = false;
    float pnGain = 4.0f;
    float terminalZone = 0.f;
    uintptr_t base = 0;

    // Copied by value at Configure() so detours never chase Config pointers.
    FieldSet mslFs[2];                // [0] Player, [1] Enemy
    FieldSet spwFs[2][kSpwCount];     // [0] Player, [1] Enemy

    void* mslTarget = nullptr;
    hook::InstallResult mslInstall;
    void* spwTarget = nullptr;
    hook::InstallResult spwInstall;

    double lastTry = 0.0;
    int tries = 0;
    double lastSummary = 0.0;

    // Game-thread frame clock shared by MSL and SPW detours.
    uint32_t frameId = 0;
    double lastFrameQpc = 0.0;
    double lastMslQpc = 0.0;

    // Detour counters (Interlocked).
    volatile LONG64 mslCalls = 0;
    volatile LONG64 mslSlots = 0;
    volatile LONG64 mslApplied = 0;
    volatile LONG64 spwCalls = 0;
    volatile LONG64 spwApplied = 0;
    volatile LONG64 spwSkipped = 0;
    volatile LONG64 spwUnknownCaller = 0;
    volatile LONG64 playerSlots = 0;
    volatile LONG64 enemySlots = 0;
    volatile LONG64 computed = 0;
    volatile LONG64 badTarget = 0;
    volatile LONG64 noTarget = 0;
    volatile LONG64 badTobj = 0;
    volatile LONG64 badObjArray = 0;
    volatile LONG64 badObjPtr = 0;
    volatile LONG64 badParts = 0;
    volatile LONG64 badPartRead = 0;
    volatile LONG objCountSeen = 0;
    volatile LONG64 badGeometry = 0;
    volatile LONG64 writeFails = 0;
    volatile LONG64 quietTerminal = 0;
    volatile LONG64 outOfCone = 0;
    volatile LONG64 fastCallbacks = 0;
    volatile LONG fastWarned = 0;
    volatile LONG maxCorrMilliDeg = 0;

    TargetCacheEntry cache[kTargetCache];
    Detail details[kDetails];
    volatile LONG detailWritten = 0;
    volatile LONG detailOverflow = 0;
    volatile LONG detailOverflowSeen = 0;

    TgtDebug tgtDbg[kTgtDebug];
    volatile LONG tgtDbgWritten = 0;
    volatile LONG tgtDbgLogged = 0;

    // Step 2 lambda statistics (micro-rad/frame).
    volatile LONG64 lambdaSumMicro = 0;
    volatile LONG64 lambdaSamples = 0;
    volatile LONG lambdaMaxMicro = 0;

    // Guidance-liveness watchdog for FUN_14013ECA0 (Tick side only).
    LONG64 lastSeenCalls = 0;
    double lastProgress = 0.0;
    bool stallLogged = false;
};

State g;

// Option A shadow .wpb records (16 plain-MSL slots, P resides at +0x10 inside each
// 0x80-byte aligned block so P-0x10 .. P+0x4F is covered cleanly).
alignas(16) uint8_t g_shadowP[16][0x80] = {};

using MslGuidanceFn = void (*)(void* ctrl);
using SpwSteerFn = void (*)(void* slot, const float* aimPoint, float fps,
                            float turnRateDegPerSec, float startAngDeg);

void* volatile g_mslTramp = nullptr;
void* volatile g_spwTramp = nullptr;

template <typename Fn>
Fn WaitTramp(void* volatile* trampPtr) {
    void* t = *trampPtr;
    for (int i = 0; i < 100 && t == nullptr; ++i) {
        ::SwitchToThread();
        t = *trampPtr;
    }
    while (t == nullptr) {
        ::SwitchToThread();
        t = *trampPtr;
    }
    return reinterpret_cast<Fn>(t);
}

// ---- caches & telemetry ----------------------------------------------------
void AdvanceFrameId(double now, bool isMslTick) {
    if (g.lastFrameQpc == 0.0) {
        g.lastFrameQpc = now;
        g.frameId = 1;
    } else if ((now - g.lastFrameQpc) > 0.003) {
        ++g.frameId;
        g.lastFrameQpc = now;
    }
    if (isMslTick) {
        if (g.lastMslQpc != 0.0) {
            const double dt = now - g.lastMslQpc;
            if (dt > 0.0 && dt < (1.0 / 330.0)) {
                ::InterlockedIncrement64(&g.fastCallbacks);
            }
        }
        g.lastMslQpc = now;
    }
}

TargetCacheEntry* CacheFind(uint32_t key) {
    TargetCacheEntry* freeEntry = nullptr;
    TargetCacheEntry* lru = nullptr;
    for (int i = 0; i < kTargetCache; ++i) {
        TargetCacheEntry& e = g.cache[i];
        if (e.velState.valid && e.key == key) return &e;
        if (!e.velState.valid) {
            if (freeEntry == nullptr) freeEntry = &e;
        } else if (lru == nullptr || e.lastFrame < lru->lastFrame) {
            lru = &e;
        }
    }
    if (freeEntry == nullptr) freeEntry = lru;
    if (freeEntry != nullptr) {
        *freeEntry = TargetCacheEntry();
        freeEntry->key = key;
        freeEntry->lastFrame = g.frameId;
        return freeEntry;
    }
    return nullptr;
}

Vec3 TargetVelocity(uint8_t tObj, uint8_t tPart, const Vec3& T, uint32_t frameId, float fps) {
    const uint32_t tKey = (static_cast<uint32_t>(tObj) << 8) | static_cast<uint32_t>(tPart);
    TargetCacheEntry* te = CacheFind(tKey);
    if (te == nullptr) return Vec3();
    te->lastFrame = frameId;
    constexpr float kPosUnitsPerMetre = 5.12f;
    constexpr float kMaxTargetSpeedMps = 1200.f;
    const float f = (std::isfinite(fps) && fps >= 1.f && fps <= 1000.f) ? fps : 60.f;
    const float maxTargetStep = kMaxTargetSpeedMps / f * kPosUnitsPerMetre;
    return msl_steer::UpdateTargetVel(te->velState, frameId, T, maxTargetStep);
}

void RecordDetail(int tag, int tObj, int tPart, float amount, const msl_steer::PnOutput& out,
                  float speed) {
    const LONG idx = ::InterlockedIncrement(&g.detailWritten) - 1;
    if (idx < 0 || idx >= kDetails) {
        ::InterlockedCompareExchange(&g.detailOverflow, 1, 0);
        return;
    }
    Detail& d = g.details[idx];
    d.tag = tag;
    d.tObj = tObj;
    d.tPart = tPart;
    d.amountBits = FBits(amount);
    d.rangeBits = FBits(out.range);
    d.thetaBits = FBits(out.theta);
    d.thetaMaxBits = FBits(out.thetaMax);
    d.speedBits = FBits(speed);
    d.lambdaBits = FBits(out.lambdaDot);
    d.omegaPnBits = FBits(out.omegaPn);
    d.omegaPBits = FBits(out.omegaPursuit);
    d.turnBits = FBits(out.turnRad);
    d.vn0 = FBits(out.vNew.x);
    d.vn1 = FBits(out.vNew.y);
    d.vn2 = FBits(out.vNew.z);
    ::InterlockedExchange(&d.ready, 1);
}

void ResolveWorldObjArray(uintptr_t& outArr, uint8_t& outCount, uint8_t& outPlayerIdx) {
    outArr = 0;
    outCount = 0;
    outPlayerIdx = 0xFF;

    uintptr_t world = 0;
    if (mem::Read<uint64_t>(g.base + kRvaWorldGlobal, world) && world != 0) {
        mem::Read<uint64_t>(world + 0x697B8, outArr);
        mem::Read<uint8_t>(world + 0x697EC, outCount);
        g.objCountSeen = outCount;
    }
    mem::Read<uint8_t>(g.base + kRvaPlayerIdx, outPlayerIdx);
}

bool ResolveTargetPart(uintptr_t objArray, uint8_t objCount, uint8_t tObj, uint8_t tPart,
                       uintptr_t& outPart) {
    outPart = 0;
    const uint32_t limit = (objCount > 0) ? static_cast<uint32_t>(objCount) : 64u;
    if (static_cast<uint32_t>(tObj) >= limit) {
        ::InterlockedIncrement64(&g.badTobj);
        ::InterlockedIncrement64(&g.badTarget);
        return false;
    }
    if (objArray == 0) {
        ::InterlockedIncrement64(&g.badObjArray);
        ::InterlockedIncrement64(&g.badTarget);
        return false;
    }
    uintptr_t obj = 0;
    if (!mem::Read<uint64_t>(objArray + static_cast<uintptr_t>(tObj) * 8, obj) ||
        obj < 0x10000) {
        ::InterlockedIncrement64(&g.badObjPtr);
        ::InterlockedIncrement64(&g.badTarget);
        return false;
    }
    uintptr_t parts = 0;
    if (!mem::Read<uint64_t>(obj + 0x110, parts) || parts < 0x10000) {
        ::InterlockedIncrement64(&g.badParts);
        ::InterlockedIncrement64(&g.badTarget);
        return false;
    }
    const uintptr_t part = parts + static_cast<uintptr_t>(tPart) * 0x520;
    if (!mem::IsReadable(part + 0x1F0, 0x18) || !mem::IsReadable(part + 0x258, 16)) {
        ::InterlockedIncrement64(&g.badPartRead);
        ::InterlockedIncrement64(&g.badTarget);
        return false;
    }
    outPart = part;
    return true;
}

// Exact replica of FUN_1400907E0 (and 0x13EE56..0x13EF54): returns true if the
// target currently has an active decoy closer to the missile than the target part.
bool IsDecoyCloser(uintptr_t targetPart, const Vec3& missilePos, const Vec3& targetPos) {
    uint32_t status = 0;
    if (!mem::Read<uint32_t>(targetPart + 0x1F0, status) || (status & 0x100u) == 0) {
        return false;
    }
    uintptr_t decoy = 0;
    if (!mem::Read<uint64_t>(targetPart + 0x360, decoy) || decoy < 0x10000) {
        return false;
    }
    Vec3 decoyPos;
    if (!mem::ReadVec3(decoy + 0x5E0, decoyPos) || !mem::IsFinite(decoyPos)) {
        return false;
    }
    return LengthSq(decoyPos - missilePos) < LengthSq(targetPos - missilePos);
}

// ---- unified closed-form Euler PN steering core ---------------------------
struct EulerSteerResult {
    bool ok = false;
    bool terminal = false;
    bool inCone = false;
    float pitch = 0.f;
    float yaw = 0.f;
    float roll = 0.f;
};

EulerSteerResult SteerEulerSlot(const Vec3& pos, const Vec3& euler, float speed, const Vec3& T,
                                const Vec3& Vt, float fps, float amount, float maxRotDegPerSec,
                                float coneHalfDeg, float navConstant, float terminalZone, int tag,
                                uint8_t tObj, uint8_t tPart) {
    EulerSteerResult res;
    if (!mem::IsFinite(pos) || !mem::IsFinite(euler) || !mem::IsFinite(T) ||
        !std::isfinite(speed) || !(speed > 1e-3f) || speed > 1e5f) {
        return res;
    }

    const Vec3 fwd = msl_steer::EulerToFwd(euler.x, euler.y);

    msl_steer::PnInput in;
    in.p = pos;
    in.v = fwd * speed;
    in.target = T;
    in.targetVel = Vt;
    in.gameFps = (std::isfinite(fps) && fps >= 1.f && fps <= 1000.f) ? fps : 60.f;
    in.amount = Clampf(amount, 0.f, 1.f);
    in.maxRotationDegPerSec = (maxRotDegPerSec > 0.f) ? maxRotDegPerSec : 180.f;
    in.navConstant = (navConstant > 0.5f) ? navConstant : 4.0f;

    msl_steer::PnOutput out;
    if (!msl_steer::ComputePn(in, out)) {
        return res;
    }

    ::InterlockedIncrement64(&g.computed);
    {
        const LONG64 micro = static_cast<LONG64>(out.lambdaDot * 1.0e6f);
        ::InterlockedExchangeAdd64(&g.lambdaSumMicro, micro);
        ::InterlockedIncrement64(&g.lambdaSamples);
        for (;;) {
            const LONG cur = g.lambdaMaxMicro;
            if (micro <= static_cast<LONG64>(cur)) break;
            if (::InterlockedCompareExchange(&g.lambdaMaxMicro, static_cast<LONG>(micro), cur) ==
                cur) {
                break;
            }
        }
    }
    const float turnDeg = out.turnRad * 57.29577951308232f;
    const LONG turnMilli = static_cast<LONG>(turnDeg * 1000.0f);
    for (;;) {
        const LONG cur = g.maxCorrMilliDeg;
        if (turnMilli <= cur) break;
        if (::InterlockedCompareExchange(&g.maxCorrMilliDeg, turnMilli, cur) == cur) break;
    }
    if (out.turnRad > 0.0005f) {
        RecordDetail(tag, tObj, tPart, in.amount, out, speed);
    }

    res.ok = true;
    if (terminalZone > 0.f && out.range < terminalZone * 5.12f) {
        res.terminal = true;
        return res;
    }
    res.inCone = msl_steer::InSeekerCone(fwd, T - pos, coneHalfDeg);
    if (!res.inCone) {
        return res;
    }

    Vec3 dirNew;
    if (!Normalize(out.vNew, dirNew) ||
        !msl_steer::FwdToEuler(dirNew, euler.y, res.pitch, res.yaw, res.roll)) {
        res.ok = false;
        res.inCone = false;
        return res;
    }
    return res;
}

// ---- Hook 1: Plain MSL (FUN_14013ECA0, Option A) ---------------------------
ACZ_NOINLINE void MslPnDetour(void* ctrl) {
    MslGuidanceFn tramp = WaitTramp<MslGuidanceFn>(&g_mslTramp);
    const uintptr_t c = reinterpret_cast<uintptr_t>(ctrl);
    if (!g.wanted || !g.mslWanted || c < 0x10000) {
        tramp(ctrl);
        return;
    }

    ::InterlockedIncrement64(&g.mslCalls);
    AdvanceFrameId(NowQpc(), /*isMslTick=*/true);

    uint32_t mask = 0;
    if (!mem::Read<uint32_t>(c + 0x6E8, mask) || mask == 0) {
        tramp(ctrl);
        return;
    }

    float gameFps = 60.f;
    {
        uint32_t fpsU32 = 0;
        if (mem::Read<uint32_t>(c + 0x6EC, fpsU32) && fpsU32 >= 1 && fpsU32 <= 1000) {
            gameFps = static_cast<float>(fpsU32);
        }
    }
    float speedFps = gameFps;
    {
        uint8_t fpsU8 = 0;
        if (mem::Read<uint8_t>(c + 0x28, fpsU8) && fpsU8 >= 1) {
            speedFps = static_cast<float>(fpsU8);
        }
    }

    uintptr_t worldArr = 0;
    uint8_t worldCount = 0;
    uint8_t playerIdx = 0xFF;
    ResolveWorldObjArray(worldArr, worldCount, playerIdx);

    uintptr_t objArray = 0;
    uintptr_t ctrlOwner = 0;
    if (mem::Read<uint64_t>(c + 0x08, ctrlOwner) && ctrlOwner != 0) {
        mem::Read<uint64_t>(ctrlOwner, objArray);
    }
    if (objArray != 0 && playerIdx != 0xFF) {
        uintptr_t probe = 0;
        if (!mem::Read<uint64_t>(objArray + static_cast<uintptr_t>(playerIdx) * 8, probe) ||
            probe < 0x10000) {
            if (worldArr != 0) objArray = worldArr;
        }
    }
    if (objArray == 0) objArray = worldArr;

    uintptr_t origP[16] = {};
    uintptr_t shadowPtr[16] = {};
    uintptr_t swappedTgtPart[16] = {};
    bool swapped[16] = {};
    bool swappedInCone[16] = {};

    // Pre-hook pass: compute PN Euler attitude, write slot+0x10, and swap slot+0x30
    // to a per-slot shadow record with startAng=0 and lead=0.0f so vanilla does not
    // double-steer while still running integration, smoke trails, and range-kill.
    for (int i = 0; i < 16; ++i) {
        if ((mask & (1u << i)) == 0) continue;
        ::InterlockedIncrement64(&g.mslSlots);
        const uintptr_t slot = c + 0x158 + static_cast<uintptr_t>(i) * 0x58;

        uint8_t owner = 0xFF;
        if (!mem::Read<uint8_t>(slot + 0x44, owner) || owner == 0xFF) continue;
        const bool isPlayer = (owner == playerIdx);
        const FieldSet& fs = g.mslFs[isPlayer ? 0 : 1];
        if (!fs.homingForesightAmount.has_value()) continue;

        if (isPlayer) {
            ::InterlockedIncrement64(&g.playerSlots);
        } else {
            ::InterlockedIncrement64(&g.enemySlots);
        }

        uint8_t tObj = 0xFF, tPart = 0xFF;
        if (!mem::Read<uint8_t>(slot + 0x42, tObj) || !mem::Read<uint8_t>(slot + 0x43, tPart)) {
            continue;
        }
        if (tObj == 0xFF || tPart == 0xFF) {
            ::InterlockedIncrement64(&g.noTarget);
            continue;
        }

        uintptr_t targetPart = 0;
        if (!ResolveTargetPart(objArray, worldCount, tObj, tPart, targetPart)) continue;

        Vec3 pos, euler, T;
        float curSpeed = 0.f;
        uint32_t partFlags = 0;
        if (!mem::ReadVec3(slot + 0x00, pos) || !mem::ReadVec3(slot + 0x10, euler) ||
            !mem::Read<float>(slot + 0x3C, curSpeed) ||
            !mem::ReadVec3(targetPart + 0x258, T) ||
            !mem::Read<uint32_t>(targetPart + 0x1F8, partFlags)) {
            continue;
        }

        {
            const LONG ti = ::InterlockedIncrement(&g.tgtDbgWritten) - 1;
            if (ti >= 0 && ti < kTgtDebug) {
                TgtDebug& dbg = g.tgtDbg[ti];
                dbg.tObj = tObj;
                dbg.tPart = tPart;
                dbg.partFlags = static_cast<LONG>(partFlags & 0xFFu);
                dbg.px = FBits(pos.x);
                dbg.py = FBits(pos.y);
                dbg.pz = FBits(pos.z);
                dbg.tx = FBits(T.x);
                dbg.ty = FBits(T.y);
                dbg.tz = FBits(T.z);
                ::InterlockedExchange(&dbg.ready, 1);
            }
        }

        // Exact ECM lock-break check (0x13ED8D..0x13EDD6): leave slot to vanilla so
        // vanilla clears slot+0x42/+0x43 cleanly inside 3000 m (235929600 units^2).
        if ((partFlags & 0x08u) != 0 && LengthSq(T - pos) <= 235929600.0f) {
            continue;
        }

        // Decoy check (0x13EE56..0x13EF54): let vanilla steer onto the decoy.
        if (IsDecoyCloser(targetPart, pos, T)) {
            continue;
        }

        uintptr_t P = 0;
        if (!mem::Read<uint64_t>(slot + 0x30, P) || P < 0x10000) continue;
        if (!mem::ReadBytes(P - 0x10, g_shadowP[i], 0x60)) continue;

        uint32_t dataOff = 0;
        std::memcpy(&dataOff, g_shadowP[i], 4);
        const uint8_t recType = g_shadowP[i][0x10 + 0x48];
        if (dataOff != 0x10u || recType != 2u) continue;

        const uint8_t rawStartAng = g_shadowP[i][0x10 + 0x4A];
        const float vanillaCone =
            (rawStartAng > 0 && rawStartAng <= 180) ? static_cast<float>(rawStartAng) : 90.f;
        const float coneHalfDeg = msl_steer::ResolveConeHalfDeg(
            vanillaCone, fs.maxHomingAngle.has_value(), fs.maxHomingAngle.value_or(0.f));
        const float maxRotDeg = fs.maxRotationAngle ? *fs.maxRotationAngle : 180.f;

        const float speedNext = msl_steer::PredictMslNextSpeed(curSpeed, speedFps);
        const Vec3 Vt = TargetVelocity(tObj, tPart, T, g.frameId, gameFps);

        const EulerSteerResult r =
            SteerEulerSlot(pos, euler, speedNext, T, Vt, gameFps, *fs.homingForesightAmount,
                           maxRotDeg, coneHalfDeg, g.pnGain, g.terminalZone, 0, tObj, tPart);
        if (!r.ok) {
            ::InterlockedIncrement64(&g.badGeometry);
            continue;
        }
        if (g.dryRun) continue;
        if (r.terminal) {
            ::InterlockedIncrement64(&g.quietTerminal);
            continue;
        }

        // Suppress vanilla steering in FUN_14013ECA0 with both startAng=0 and lead=0.
        g_shadowP[i][0x10 + 0x4A] = 0;
        const float zeroLead = 0.0f;
        std::memcpy(g_shadowP[i] + 0x10 + 0x2C, &zeroLead, 4);
        const uintptr_t sp = reinterpret_cast<uintptr_t>(g_shadowP[i] + 0x10);

        if (!mem::Write<uint64_t>(slot + 0x30, sp)) {
            ::InterlockedIncrement64(&g.writeFails);
            continue;
        }
        if (r.inCone) {
            if (!mem::WriteVec3(slot + 0x10, Vec3(r.pitch, r.yaw, r.roll))) {
                mem::Write<uint64_t>(slot + 0x30, P);  // revert shadow swap cleanly
                ::InterlockedIncrement64(&g.writeFails);
                continue;
            }
            ::InterlockedIncrement64(&g.mslApplied);
        } else {
            ::InterlockedIncrement64(&g.outOfCone);
        }

        origP[i] = P;
        shadowPtr[i] = sp;
        swappedTgtPart[i] = targetPart;
        swapped[i] = true;
        swappedInCone[i] = r.inCone;
    }

    tramp(ctrl);

    // Post-hook pass: restore original .wpb pointer and keep warning/RWR bits live.
    uint32_t postMask = 0;
    mem::Read<uint32_t>(c + 0x6E8, postMask);
    for (int i = 0; i < 16; ++i) {
        if (!swapped[i]) continue;
        const uintptr_t slot = c + 0x158 + static_cast<uintptr_t>(i) * 0x58;
        uint64_t curP = 0;
        if (mem::Read<uint64_t>(slot + 0x30, curP) && curP == shadowPtr[i]) {
            mem::Write<uint64_t>(slot + 0x30, origP[i]);
        }
        if ((postMask & (1u << i)) != 0 && swappedInCone[i]) {
            uint8_t flags = 0;
            if (mem::Read<uint8_t>(slot + 0x47, flags)) {
                mem::Write<uint8_t>(slot + 0x47, static_cast<uint8_t>(flags | 0x01u));
            }
            uint32_t alertFlags = 0;
            if (mem::Read<uint32_t>(swappedTgtPart[i] + 0x1FC, alertFlags)) {
                mem::Write<uint32_t>(swappedTgtPart[i] + 0x1FC, alertFlags | 0x04000000u);
            }
        }
    }
}

// ---- Hook 2: Special Weapons (FUN_140090A60) -------------------------------
bool ClassifySpwCaller(uintptr_t callerRva, uintptr_t slot, SpwKind& outKind, bool& outIsSod) {
    outIsSod = false;
    switch (callerRva) {
        case kCallerQaam:
            outKind = SpwKind::Qaam;
            return true;
        case kCallerSaam:
            outKind = SpwKind::Saam;
            return true;
        case kCallerXagm:
            outKind = SpwKind::Xagm;
            return true;
        case kCallerLasm:
            outKind = SpwKind::Lasm;
            return true;
        case kCallerSod:
            outIsSod = true;
            return false;
        case kCallerXmaaXlaa: {
            // XMAA and XLAA share FUN_14009E030; identify the controller via its vtable.
            const uintptr_t vtXmaa = g.base + kVtableXmaa;
            const uintptr_t vtXlaa = g.base + kVtableXlaa;
            for (int i = 0; i < 16; ++i) {
                const uintptr_t off = 0x80u + static_cast<uintptr_t>(i) * 0x68u;
                if (slot < off) continue;
                const uintptr_t ctrl = slot - off;
                uintptr_t vt = 0;
                if (!mem::Read<uint64_t>(ctrl, vt)) continue;
                if (vt != vtXlaa && vt != vtXmaa) continue;
                uint32_t mask = 0;
                if (!mem::Read<uint32_t>(ctrl + 0x5C, mask) || (mask & (1u << i)) == 0) continue;
                outKind = (vt == vtXlaa) ? SpwKind::Xlaa : SpwKind::Xmaa;
                return true;
            }
            return false;
        }
        default:
            return false;
    }
}

ACZ_NOINLINE void SpwSteerDetour(void* slotPtr, const float* aimPoint, float fps,
                                 float turnRateDegPerSec, float startAngDeg) {
#if defined(_MSC_VER)
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
#else
    const uintptr_t caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
#endif
    SpwSteerFn tramp = WaitTramp<SpwSteerFn>(&g_spwTramp);
    auto callVanilla = [&]() { tramp(slotPtr, aimPoint, fps, turnRateDegPerSec, startAngDeg); };

    const uintptr_t slot = reinterpret_cast<uintptr_t>(slotPtr);
    if (!g.wanted || !g.spwWanted || slot < 0x10000) {
        callVanilla();
        return;
    }

    ::InterlockedIncrement64(&g.spwCalls);

    const uintptr_t callerRva = (caller >= g.base) ? (caller - g.base) : 0;
    SpwKind kind = SpwKind::Qaam;
    bool isSod = false;
    if (!ClassifySpwCaller(callerRva, slot, kind, isSod)) {
        if (isSod) {
            ::InterlockedIncrement64(&g.spwSkipped);
        } else {
            ::InterlockedIncrement64(&g.spwUnknownCaller);
        }
        callVanilla();
        return;
    }

    uint8_t owner = 0xFF, tObj = 0xFF, tPart = 0xFF;
    if (!mem::Read<uint8_t>(slot + 0x50, owner) ||
        !mem::Read<uint8_t>(slot + 0x52, tObj) ||
        !mem::Read<uint8_t>(slot + 0x53, tPart) ||
        owner == 0xFF || tObj == 0xFF || tPart == 0xFF) {
        ::InterlockedIncrement64(&g.spwSkipped);
        callVanilla();
        return;
    }

    uintptr_t objArray = 0;
    uint8_t objCount = 0;
    uint8_t playerIdx = 0xFF;
    ResolveWorldObjArray(objArray, objCount, playerIdx);
    if (objArray == 0) {
        ::InterlockedIncrement64(&g.spwSkipped);
        callVanilla();
        return;
    }

    const bool isPlayer = (owner == playerIdx);
    const FieldSet& fs = g.spwFs[isPlayer ? 0 : 1][static_cast<int>(kind)];
    if (!fs.homingForesightAmount.has_value()) {
        ::InterlockedIncrement64(&g.spwSkipped);
        callVanilla();
        return;
    }

    if (isPlayer) {
        ::InterlockedIncrement64(&g.playerSlots);
    } else {
        ::InterlockedIncrement64(&g.enemySlots);
    }

    AdvanceFrameId(NowQpc(), /*isMslTick=*/false);

    uintptr_t targetPart = 0;
    if (!ResolveTargetPart(objArray, objCount, tObj, tPart, targetPart)) {
        callVanilla();
        return;
    }

    Vec3 pos, euler, vel, T;
    if (!mem::ReadVec3(slot + 0x00, pos) || !mem::ReadVec3(slot + 0x10, euler) ||
        !mem::ReadVec3(slot + 0x20, vel) || !mem::ReadVec3(targetPart + 0x258, T)) {
        ::InterlockedIncrement64(&g.spwSkipped);
        callVanilla();
        return;
    }

    // LASM sea-skimming cruise (>200 m): keep vanilla terrain waypoint steering.
    if (kind == SpwKind::Lasm && LengthSq(T - pos) >= 1048575.0f) {
        ::InterlockedIncrement64(&g.spwSkipped);
        callVanilla();
        return;
    }

    // Decoy active: let vanilla FUN_140090A60 steer onto the decoy point in `aimPoint`.
    if (IsDecoyCloser(targetPart, pos, T)) {
        ::InterlockedIncrement64(&g.spwSkipped);
        callVanilla();
        return;
    }

    const float effFps = (std::isfinite(fps) && fps >= 1.f && fps <= 1000.f) ? fps : 60.f;
    const float speed = Length(vel);
    if (!(speed > 1e-3f) || speed > 1e5f || !std::isfinite(speed)) {
        ::InterlockedIncrement64(&g.spwSkipped);
        callVanilla();
        return;
    }

    const Vec3 Vt = TargetVelocity(tObj, tPart, T, g.frameId, effFps);
    const float vanillaCone =
        (std::isfinite(startAngDeg) && startAngDeg > 0.f && startAngDeg <= 180.f) ? startAngDeg
                                                                                   : 90.f;
    const float coneHalfDeg = msl_steer::ResolveConeHalfDeg(
        vanillaCone, fs.maxHomingAngle.has_value(), fs.maxHomingAngle.value_or(0.f));
    const float maxRotDeg = fs.maxRotationAngle ? *fs.maxRotationAngle : 180.f;
    const int tag = 1 + static_cast<int>(kind);

    const EulerSteerResult r =
        SteerEulerSlot(pos, euler, speed, T, Vt, effFps, *fs.homingForesightAmount, maxRotDeg,
                       coneHalfDeg, g.pnGain, g.terminalZone, tag, tObj, tPart);
    if (!r.ok) {
        ::InterlockedIncrement64(&g.badGeometry);
        callVanilla();
        return;
    }
    if (g.dryRun) {
        callVanilla();
        return;
    }
    if (r.terminal) {
        ::InterlockedIncrement64(&g.quietTerminal);
        callVanilla();
        return;
    }
    if (!r.inCone) {
        ::InterlockedIncrement64(&g.outOfCone);
        return;  // stay straight; do not override with vanilla cone
    }

    if (!mem::WriteVec3(slot + 0x10, Vec3(r.pitch, r.yaw, r.roll))) {
        ::InterlockedIncrement64(&g.writeFails);
        callVanilla();
        return;
    }
    ::InterlockedIncrement64(&g.spwApplied);
}

// ---- hook installation (deferred) ------------------------------------------
bool InstallOneHook(uint32_t rva, const uint8_t* expectPrologue, size_t expectLen, void* detourFn,
                    void* volatile* trampOut, void*& targetOut, hook::InstallResult& irOut,
                    const char* label) {
    const uintptr_t target = g.base + rva;
    uint8_t pro[32] = {};
    if (expectLen > sizeof(pro) || !mem::ReadBytes(target, pro, expectLen) ||
        std::memcmp(pro, expectPrologue, expectLen) != 0) {
        return false;  // .text not decrypted yet (or a different game build)
    }
    hook::InstallResult ir;
    std::string why;
    if (!hook::Install(reinterpret_cast<void*>(target), detourFn, const_cast<void**>(trampOut), ir,
                       &why)) {
        L().Info("MSLPN: %s hook refused by the engine: %s", label, why.c_str());
        return false;
    }
    irOut = ir;
    targetOut = reinterpret_cast<void*>(target);
    L().Info("MSLPN: HOOK exe+0x%X (%s) installed (stole %d byte(s), %s)",
             rva, label, static_cast<int>(ir.stolenBytes), ir.reason.c_str());
    return true;
}

void LogSummary() {
    const LONG maxMilli = ::InterlockedExchange(&g.maxCorrMilliDeg, 0);
    const LONG64 lambdaSum = ::InterlockedExchange64(&g.lambdaSumMicro, 0);
    const LONG64 lambdaCount = ::InterlockedExchange64(&g.lambdaSamples, 0);
    const LONG lambdaMax = ::InterlockedExchange(&g.lambdaMaxMicro, 0);
    const LONG64 pnCount = g.computed;
    const double lambdaMeanMrad =
        (lambdaCount > 0)
            ? (static_cast<double>(lambdaSum) / static_cast<double>(lambdaCount)) / 1000.0
            : 0.0;
    const double lambdaMaxMrad = static_cast<double>(lambdaMax) / 1000.0;
    L().Key("MSLPN: mslCalls=%lld mslSlots=%lld mslApplied=%lld "
            "spwCalls=%lld spwApplied=%lld spwSkipped=%lld spwUnk=%lld "
            "player=%lld enemy=%lld computed=%lld "
            "badTarget=%lld (tobj=%lld arr=%lld obj=%lld parts=%lld partRd=%lld) noTarget=%lld "
            "objCountByte=%d badGeom=%lld writeFail=%lld terminal=%lld (zone=%.0fm) outOfCone=%lld "
            "pn=%lld lambda=%.3f/%.3f mrad/f frame=%u maxCorr=%.1fdeg dryRun=%d",
            static_cast<long long>(g.mslCalls), static_cast<long long>(g.mslSlots),
            static_cast<long long>(g.mslApplied),
            static_cast<long long>(g.spwCalls), static_cast<long long>(g.spwApplied),
            static_cast<long long>(g.spwSkipped), static_cast<long long>(g.spwUnknownCaller),
            static_cast<long long>(g.playerSlots), static_cast<long long>(g.enemySlots),
            static_cast<long long>(g.computed),
            static_cast<long long>(g.badTarget), static_cast<long long>(g.badTobj),
            static_cast<long long>(g.badObjArray), static_cast<long long>(g.badObjPtr),
            static_cast<long long>(g.badParts), static_cast<long long>(g.badPartRead),
            static_cast<long long>(g.noTarget), static_cast<int>(g.objCountSeen),
            static_cast<long long>(g.badGeometry), static_cast<long long>(g.writeFails),
            static_cast<long long>(g.quietTerminal), static_cast<double>(g.terminalZone),
            static_cast<long long>(g.outOfCone),
            static_cast<long long>(pnCount), lambdaMeanMrad, lambdaMaxMrad, g.frameId,
            static_cast<double>(maxMilli) / 1000.0, g.dryRun ? 1 : 0);
}

void DrainDetails() {
    if (g.detailOverflow != 0 && ::InterlockedExchange(&g.detailOverflowSeen, 1) == 0) {
        L().Key("MSLPN: detail log full (%d corrections logged); further corrections only "
                "counted (this notice is printed once per run)",
                kDetails);
    }
    for (int i = 0; i < kDetails; ++i) {
        Detail& d = g.details[i];
        if (d.ready == 0 || d.logged == 1) continue;
        d.logged = 1;
        const float amount = BitsF(d.amountBits);
        const float range = BitsF(d.rangeBits);
        const float theta = BitsF(d.thetaBits);
        const float thetaMax = BitsF(d.thetaMaxBits);
        const float speed = BitsF(d.speedBits);
        const float x = BitsF(d.vn0);
        const float y = BitsF(d.vn1);
        const float z = BitsF(d.vn2);
        const float lambda = BitsF(d.lambdaBits);
        const float omegaPn = BitsF(d.omegaPnBits);
        const float omegaP = BitsF(d.omegaPBits);
        const float turn = BitsF(d.turnBits);
        L().Key("MSLPN: steer[%s] tObj=%ld tPart=%ld amount=%.2f N=%.2f |R|=%.0fm "
                "|lambda|=%.6f rad/f losErr=%.2fdeg turn=%.2fdeg limit=%.2fdeg pursuit=%.5f pn=%.5f "
                "|v|=%.2f m/frame dir=(%.4f %.4f %.4f)",
                WeaponLabel(d.tag), static_cast<long>(d.tObj), static_cast<long>(d.tPart),
                static_cast<double>(amount), static_cast<double>(g.pnGain),
                static_cast<double>(range / 5.12f),
                static_cast<double>(lambda),
                static_cast<double>(theta * 57.29577951308232f),
                static_cast<double>(turn * 57.29577951308232f),
                static_cast<double>(thetaMax * 57.29577951308232f),
                static_cast<double>(omegaP), static_cast<double>(omegaPn),
                static_cast<double>(speed / 5.12f), static_cast<double>(x), static_cast<double>(y),
                static_cast<double>(z));
    }
}

void GuidanceWatchdog(double now) {
    if (!g.mslHooked) return;
    const LONG64 callsNow = g.mslCalls;
    if (callsNow != g.lastSeenCalls) {
        g.lastSeenCalls = callsNow;
        g.lastProgress = now;
        if (g.stallLogged) {
            g.stallLogged = false;
            L().Key("MSLPN: plain-MSL guidance is running again (mslCalls=%lld)",
                    static_cast<long long>(callsNow));
        }
        return;
    }
    if (g.lastProgress == 0.0) {
        g.lastProgress = now;
        return;
    }
    if (!g.stallLogged && (now - g.lastProgress) > 5.0) {
        g.stallLogged = true;
        L().Key("MSLPN: FUN_14013ECA0 has not been entered for >5 s (world gate "
                "world+0xA8790 bit 0x10000000, paused, or a loading screen) - no plain-MSL "
                "steering is happening right now");
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
bool Wanted(const Config& cfg) {
    if (!cfg.runtime.guidanceOverride) return false;
    if (cfg.runtime.probe || cfg.runtime.hwWatch) return false;
    const FieldSet* pm = cfg.Resolve(Side::Player, "msl");
    const FieldSet* em = cfg.Resolve(Side::Enemy, "msl");
    if ((pm != nullptr && pm->homingForesightAmount.has_value()) ||
        (em != nullptr && em->homingForesightAmount.has_value())) {
        return true;
    }
    for (int k = 0; k < kSpwCount; ++k) {
        const SpwKind kind = static_cast<SpwKind>(k);
        if (ResolveSpwFieldSet(cfg, Side::Player, kind).homingForesightAmount.has_value()) {
            return true;
        }
        if (ResolveSpwFieldSet(cfg, Side::Enemy, kind).homingForesightAmount.has_value()) {
            return true;
        }
    }
    return false;
}

void Configure(const Config& cfg, uintptr_t exeBase) {
    g = State();
    g.wanted = true;
    g.base = exeBase;
    g.dryRun = cfg.runtime.dryRun;
    g.pnGain = (cfg.runtime.pnGain > 0.5f) ? cfg.runtime.pnGain : 4.0f;
    g.terminalZone = (cfg.runtime.terminalZone > 0.f) ? cfg.runtime.terminalZone : 0.f;

    g.mslFs[0] = CopyEnabledFieldSet(cfg.Resolve(Side::Player, "msl"));
    g.mslFs[1] = CopyEnabledFieldSet(cfg.Resolve(Side::Enemy, "msl"));
    g.mslWanted =
        g.mslFs[0].homingForesightAmount.has_value() || g.mslFs[1].homingForesightAmount.has_value();

    g.spwWanted = false;
    for (int k = 0; k < kSpwCount; ++k) {
        const SpwKind kind = static_cast<SpwKind>(k);
        g.spwFs[0][k] = ResolveSpwFieldSet(cfg, Side::Player, kind);
        g.spwFs[1][k] = ResolveSpwFieldSet(cfg, Side::Enemy, kind);
        if (g.spwFs[0][k].homingForesightAmount.has_value() ||
            g.spwFs[1][k].homingForesightAmount.has_value()) {
            g.spwWanted = true;
        }
    }
    std::memset(g_shadowP, 0, sizeof(g_shadowP));

    const float pa = g.mslFs[0].homingForesightAmount.value_or(0.f);
    const float ea = g.mslFs[1].homingForesightAmount.value_or(0.f);
    L().Info("MSLPN: unified closed-form Euler PN armed: msl=%d (exe+0x%X), spw=%d (exe+0x%X), "
             "[player] msl=%.2f, [enemy] msl=%.2f, N=%.2f, DryRun=%d",
             g.mslWanted ? 1 : 0, kRvaMslGuidance, g.spwWanted ? 1 : 0, kRvaSpwSteer,
             static_cast<double>(pa), static_cast<double>(ea),
             static_cast<double>(g.pnGain), g.dryRun ? 1 : 0);
    if (g.spwWanted) {
        L().Info("MSLPN: [player] spw amounts: qaam=%.2f saam=%.2f xlaa=%.2f xmaa=%.2f "
                 "xagm=%.2f lasm=%.2f",
                 static_cast<double>(g.spwFs[0][0].homingForesightAmount.value_or(-1.f)),
                 static_cast<double>(g.spwFs[0][1].homingForesightAmount.value_or(-1.f)),
                 static_cast<double>(g.spwFs[0][2].homingForesightAmount.value_or(-1.f)),
                 static_cast<double>(g.spwFs[0][3].homingForesightAmount.value_or(-1.f)),
                 static_cast<double>(g.spwFs[0][4].homingForesightAmount.value_or(-1.f)),
                 static_cast<double>(g.spwFs[0][5].homingForesightAmount.value_or(-1.f)));
    }
    if (g.terminalZone > 0.f) {
        L().Info("MSLPN: terminal hand-back ACTIVE at %.0f m ([runtime] TerminalZone)",
                 static_cast<double>(g.terminalZone));
    } else {
        L().Info("MSLPN: full PN for the whole flight (TerminalZone=0)");
    }
}

void Tick() {
    if (!g.wanted) return;
    const double now = NowQpc();
    const bool mslPending = g.mslWanted && !g.mslHooked;
    const bool spwPending = g.spwWanted && !g.spwHooked;
    if ((mslPending || spwPending) && !g.gaveUp) {
        if ((now - g.lastTry) >= 0.2) {
            g.lastTry = now;
            ++g.tries;
            if (mslPending) {
                if (InstallOneHook(kRvaMslGuidance, kMslPrologue, sizeof(kMslPrologue),
                                   reinterpret_cast<void*>(&MslPnDetour), &g_mslTramp,
                                   g.mslTarget, g.mslInstall, "plain-MSL")) {
                    g.mslHooked = true;
                    g.lastProgress = now;
                    g.lastSeenCalls = g.mslCalls;
                }
            }
            if (spwPending) {
                if (InstallOneHook(kRvaSpwSteer, kSpwPrologue, sizeof(kSpwPrologue),
                                   reinterpret_cast<void*>(&SpwSteerDetour), &g_spwTramp,
                                   g.spwTarget, g.spwInstall, "SPW")) {
                    g.spwHooked = true;
                }
            }
            if ((g.mslWanted && !g.mslHooked) || (g.spwWanted && !g.spwHooked)) {
                if (g.tries >= 300) {
                    g.gaveUp = true;
                    L().Info("MSLPN: hook(s) not installed after 60 s (msl=%d spw=%d)",
                             g.mslHooked ? 1 : 0, g.spwHooked ? 1 : 0);
                } else if (g.tries == 1) {
                    L().Info("MSLPN: waiting for the SteamStub-decrypted .text (retry every "
                             "200 ms, max 60 s) - this is expected");
                }
            }
        }
    }

    DrainDetails();
    for (int i = 0; i < kTgtDebug; ++i) {
        TgtDebug& d = g.tgtDbg[i];
        if (d.ready == 0 || d.logged == 1) continue;
        d.logged = 1;
        if (::InterlockedCompareExchange(&g.tgtDbgLogged, 1, 0) == 0) {
            L().Key("MSLPN: target debug (first %d resolved targets; flags=byte[part+0x1F8]):",
                    kTgtDebug);
        }
        L().Key("MSLPN:   tObj=%d tPart=%d flags=0x%02X pos=(%.1f %.1f %.1f) T=(%.1f %.1f %.1f)",
                static_cast<int>(d.tObj), static_cast<int>(d.tPart),
                static_cast<int>(d.partFlags), static_cast<double>(BitsF(d.px)),
                static_cast<double>(BitsF(d.py)), static_cast<double>(BitsF(d.pz)),
                static_cast<double>(BitsF(d.tx)), static_cast<double>(BitsF(d.ty)),
                static_cast<double>(BitsF(d.tz)));
    }
    if (g.tgtDbgWritten > kTgtDebug && ::InterlockedCompareExchange(&g.tgtDbgLogged, 2, 1) == 1) {
        L().Key("MSLPN: target debug overflow (%lld more resolved targets)",
                static_cast<long long>(g.tgtDbgWritten - kTgtDebug));
    }

    GuidanceWatchdog(now);
    if (g.fastCallbacks > 32 && ::InterlockedCompareExchange(&g.fastWarned, 1, 0) == 0) {
        L().Info("MSLPN: WARNING FUN_14013ECA0 is being called more than ~330 times/s "
                 "(count=%lld). Target velocity may degrade.",
                 static_cast<long long>(g.fastCallbacks));
    }
    if (AnyHooked() && (now - g.lastSummary) >= 2.0) {
        g.lastSummary = now;
        LogSummary();
    }
}

void Shutdown() {
    if (g.mslHooked && g.mslTarget != nullptr) {
        if (!hook::Remove(g.mslTarget, g.mslInstall)) {
            L().Info("MSLPN: cannot restore prologue at %s - keeping hook and trampoline alive",
                     mem::Hex(reinterpret_cast<uintptr_t>(g.mslTarget)).c_str());
        } else {
            g.mslTarget = nullptr;
            g.mslHooked = false;
            ::InterlockedExchangePointer(&g_mslTramp, nullptr);
        }
    }
    if (g.spwHooked && g.spwTarget != nullptr) {
        if (!hook::Remove(g.spwTarget, g.spwInstall)) {
            L().Info("MSLPN: cannot restore prologue at %s - keeping hook and trampoline alive",
                     mem::Hex(reinterpret_cast<uintptr_t>(g.spwTarget)).c_str());
        } else {
            g.spwTarget = nullptr;
            g.spwHooked = false;
            ::InterlockedExchangePointer(&g_spwTramp, nullptr);
        }
    }
    g.wanted = false;
}

bool AnyHooked() { return g.mslHooked || g.spwHooked; }

long long AppliedCount() {
    return static_cast<long long>(g.mslApplied + g.spwApplied);
}

long long SkippedCount() {
    return static_cast<long long>(g.spwSkipped + g.outOfCone + g.quietTerminal + g.badGeometry);
}

}  // namespace msl_pn
}  // namespace acz
