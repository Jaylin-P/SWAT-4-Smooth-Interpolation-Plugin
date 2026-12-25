#include "smooth_hook.h"
#include "win_lock.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace swat4smooth {

// ============================================================================
// Minimal UE2 binary-compatible types verified across SWAT4 1.1, SWAT4X, SEF, FR, FRTE
// ============================================================================
struct UObject;
struct UClass;
struct UFunction;
struct APlayerController;
struct AActor;
struct ULevel;

struct FName {
    int32_t Index;
};

struct FString {
    wchar_t* Data;
    int32_t ArrayNum;
    int32_t ArrayMax;
};

struct FVector {
    float X;
    float Y;
    float Z;
};

struct FRotator {
    int32_t Pitch;
    int32_t Yaw;
    int32_t Roll;
};

// Verified sizeof(FCheckResult) == 0x60 (96 bytes) in Engine.dll execFastTrace;
// pad to 128 bytes for safety across all SWAT4 builds.
struct alignas(16) FCheckResult {
    FCheckResult* Next;   // +0x00
    AActor* Actor;        // +0x04
    FVector Location;     // +0x08
    FVector Normal;       // +0x14
    void* Primitive;      // +0x20
    float Time;           // +0x24
    uint8_t Tail[0x58];   // +0x28..0x7F
};

static_assert(offsetof(FCheckResult, Actor) == 0x04, "FCheckResult::Actor offset");
static_assert(offsetof(FCheckResult, Location) == 0x08, "FCheckResult::Location offset");
static_assert(offsetof(FCheckResult, Normal) == 0x14, "FCheckResult::Normal offset");
static_assert(offsetof(FCheckResult, Time) == 0x24, "FCheckResult::Time offset");

// UE2 Core.dll / Engine.dll exported function types (32-bit x86 MSVC __thiscall ABI)
using FnProcessEvent = void (__attribute__((thiscall)) *)(UObject* self, UFunction* fn, void* parms, void* result);
using FnGetName = const wchar_t* (__attribute__((thiscall)) *)(const UObject* self);
using FnGetClass = UClass* (__attribute__((thiscall)) *)(const UObject* self);
using FnIsA = int32_t (__attribute__((thiscall)) *)(const UObject* self, UClass* someClass);
using FnFindFunction = UFunction* (__attribute__((thiscall)) *)(UObject* self, FName name, int32_t global);
using FnFNameCtor = void (__attribute__((thiscall)) *)(FName* self, const wchar_t* name, int32_t findType);
using FnFStringCtorW = void (__attribute__((thiscall)) *)(FString* self, const wchar_t* src);
using FnFStringDtor = void (__attribute__((thiscall)) *)(FString* self);
using FnStaticClass = UClass* (*)();

using FnPlayerTick = void (__attribute__((thiscall)) *)(APlayerController* self, float deltaTime);
using FnPlayerCalcView = void (__attribute__((thiscall)) *)(
    APlayerController* self, AActor** viewActor, FVector* camLoc, FRotator* camRot);
using FnSingleLineCheck = int32_t (__attribute__((thiscall)) *)(
    ULevel* level, FCheckResult* hit, AActor* sourceActor,
    const FVector* end, const FVector* start, uint32_t traceFlags, FVector extent);
using FnFarMoveActor = int32_t (__attribute__((thiscall)) *)(
    ULevel* level, AActor* actor, FVector destLocation, int32_t bTest, int32_t bNoCheck, int32_t bAttachedMove);
using FnRotatorGetAxes = void (__attribute__((thiscall)) *)(
    const FRotator* self, FVector* outX, FVector* outY, FVector* outZ);
using FnScriptedPortalCtor = void* (__attribute__((thiscall)) *)(
    void* self, void* viewport, void* renderTarget, AActor* camActor,
    FVector camLoc, FRotator camRot, float fov);

// Verified UE2 reflection struct offsets (identical across SWAT4 1.1, SWAT4X, SEF, FRTE)
constexpr int32_t kOff_UObject_Name = 0x20;
constexpr int32_t kOff_UField_SuperField = 0x28;
constexpr int32_t kOff_UField_Next = 0x2C;
constexpr int32_t kOff_UStruct_Children = 0x40;
constexpr int32_t kOff_UProperty_Offset = 0x50;
constexpr int32_t kOff_UBoolProperty_BitMask = 0x74;

// Verified against SWAT4 Engine.dll execTrace:
// TRACE_Level(0x4) | TRACE_LevelGeometry(0x80) = 0x0084
// Hits ONLY static BSP world walls/floors/ceilings and static level geometry — never hits
// invisible SwatDoor collision cylinders, DoorBufferVolumes, triggers, pawns, or dynamic actors!
constexpr uint32_t kTraceFlagsAntiWallClip = 0x0084u;

struct ResolvedOffsets {
    bool valid = false;
    int32_t pcPawn = -1;
    int32_t pcUpdatePosOff = -1;
    uint32_t pcUpdatePosMask = 0;
    int32_t pcBehindViewOff = -1;
    uint32_t pcBehindViewMask = 0;
    int32_t pcExactPing = -1;
    int32_t pcFovAngle = -1;
    int32_t pcHudPage = -1;
    int32_t hudChatPanel = -1;
    int32_t actorLoc = 0x174;
    int32_t actorVel = -1;
    int32_t actorXLevel = 0xB0;
    int32_t actorRole = -1;
    int32_t actorHiddenOff = -1;
    uint32_t actorHiddenMask = 0;
    int32_t actorDeleteMeOff = -1;
    uint32_t actorDeleteMeMask = 0;
    int32_t pawnHands = -1;
    int32_t pawnEyeHeight = 0x4D0;
    int32_t pawnActiveItem = -1;
    bool pawnOffsetsAttempted = false;
};

struct ReticleOffsets {
    UClass* cls = nullptr;
    bool attempted = false;
    bool valid = false;
    int32_t bScreenAimOff = -1;
    uint32_t bScreenAimMask = 0;
    int32_t screenX = -1;
    int32_t screenY = -1;
    int32_t screenSize = -1;
    int32_t screenClipX = -1;
    int32_t screenClipY = -1;
};

struct WeaponMetaEntry {
    UClass* cls = nullptr;
    int32_t sceneReticleOff = -1;
    bool hasScopePortal = false;
};

constexpr size_t kMaxWeaponMetaCache = 32;

struct DetourPatch {
    uint8_t* target = nullptr;
    uint8_t* trampoline = nullptr;
    uint8_t savedBytes[16] = {};
    size_t patchLen = 0;
    bool chained = false;
    bool active = false;
};

// ============================================================================
// Global hook state (accessed on game thread after installation)
// ============================================================================
static WinLock g_hookInitLock;
static std::atomic<bool> g_hooksInstalled{false};
static bool g_configLoaded = false;
static SmoothConfig g_cfg;
static bool g_enabled = true;
static uint8_t* g_installedPE = nullptr;
static uint8_t* g_installedPT = nullptr;
static uint8_t* g_installedPCV = nullptr;
static uint8_t* g_installedSP = nullptr;
static size_t g_installedPELen = 0;
static size_t g_installedPTLen = 0;
static size_t g_installedPCVLen = 0;
static size_t g_installedSPLen = 0;
static bool g_installedPEChained = false;
static bool g_installedPTChained = false;
static bool g_installedPCVChained = false;
static bool g_installedSPChained = false;

static FnGetName g_fnGetName = nullptr;
static FnGetClass g_fnGetClass = nullptr;
static FnIsA g_fnIsA = nullptr;
static FnFindFunction g_fnFindFunction = nullptr;
static FnFNameCtor g_fnFNameCtor = nullptr;
static FnFStringCtorW g_fnFStringCtorW = nullptr;
static FnFStringDtor g_fnFStringDtor = nullptr;
static FnStaticClass g_fnUPropertyStaticClass = nullptr;
static FnStaticClass g_fnUBoolPropertyStaticClass = nullptr;
static FnSingleLineCheck g_fnSingleLineCheck = nullptr;
static FnFarMoveActor g_fnFarMoveActor = nullptr;
static FnRotatorGetAxes g_fnRotatorGetAxes = nullptr;

static DetourPatch g_patchProcessEvent;
static DetourPatch g_patchPlayerTick;
static DetourPatch g_patchPlayerCalcView;
static DetourPatch g_patchScriptedPortal;

static FnProcessEvent g_origProcessEvent = nullptr;
static FnPlayerTick g_origPlayerTick = nullptr;
static FnPlayerCalcView g_origPlayerCalcView = nullptr;
static FnScriptedPortalCtor g_origScriptedPortalCtor = nullptr;

static ResolvedOffsets g_off;
static ReticleOffsets g_retOff;
static WeaponMetaEntry g_weaponMetaCache[kMaxWeaponMetaCache] = {};
static size_t g_weaponMetaCount = 0;
static APlayerController* g_localPC = nullptr;
static AActor* g_lastPawn = nullptr;
static AActor* g_localHands = nullptr;
static UObject* g_localActiveItem = nullptr;
static bool g_localActiveItemHasScopePortal = false;
static bool g_inWeaponScopePortal = false;

static UFunction* g_fnClientUpdatePos = nullptr;
static UFunction* g_fnClientMessage = nullptr;
static UFunction* g_fnGetHUDPage = nullptr;
static int32_t g_adjustNameIdx[4] = {};
static int32_t g_eventTypeNameIdx = 0;
static int32_t g_onMessageNameIdx = 0;
static int32_t g_renderTextureNameIdx = 0;

// Adaptive ping smoothing state (reads native PlayerController.ExactPing in seconds)
static bool g_hasFilteredPing = false;
static float g_filteredPingMs = 0.0f;
static float g_activeSmoothTimeMs = 100.0f;

static bool g_hasPreAdjust = false;
static AActor* g_preAdjustPawn = nullptr;
static FVector g_preAdjustLoc = {0.0f, 0.0f, 0.0f};
static FVector g_smoothOffset = {0.0f, 0.0f, 0.0f};
static float g_smoothVelX = 0.0f;
static float g_smoothVelY = 0.0f;

// Exact mathematical non-overshoot clamp for critically damped spring e'' + 2*w*e' + w^2*e = 0:
// Guarantees e(t) NEVER crosses zero and NEVER bounces away from 0 for any sequence of impulses!
static inline void ClampSpringVelNonOvershoot(float e, float& v, float omega) noexcept {
    if (e > 0.001f) {
        if (v > 0.0f) v = 0.0f;
        const float minV = -omega * e;
        if (v < minV) v = minV;
    } else if (e < -0.001f) {
        if (v < 0.0f) v = 0.0f;
        const float maxV = -omega * e;
        if (v > maxV) v = maxV;
    } else {
        v = 0.0f;
    }
}

static inline float ComputeHorizontalSpringOmega() noexcept {
    const float tauXY = g_activeSmoothTimeMs * 0.001f;
    return (tauXY > 0.005f) ? (2.4f / tauXY) : 200.0f;
}

// High-frequency opposing-direction XY oscillation ("turbulence") C^1 suppression state:
// During WASD + rapid crouching, UE2 replays SavedMoves at standing vs crouched speeds on
// alternating frames (+-20 uu 180-deg flips at 10-20 Hz). Keeping normal single corrections
// strictly non-overshooting while engaging a velocity-continuous (C^1) low-pass spring during
// rapid opposing flips eliminates 200+ uu/s velocity slams (5-6x lower camera tremor energy).
static float g_xyPrevImpX = 0.0f;
static float g_xyPrevImpY = 0.0f;
static float g_xyPrevImpAge = 1.0f;
static int g_xyFlipCount = 0;
static float g_xyFlipAge = 1.0f;
static float g_xyTurbTimer = 0.0f;
static float g_xyTurbBlend = 0.0f;
static bool g_xyC1Active = false;
static uint64_t g_xyTurbActivations = 0;

// Post-PlayerTick raw horizontal (X, Y) uncaptured-jump safety net state
static bool g_hasPrevRawCamXY = false;
static float g_prevRawCamX = 0.0f;
static float g_prevRawCamY = 0.0f;
static float g_tickAbsorbedDeltaX = 0.0f;
static float g_tickAbsorbedDeltaY = 0.0f;
static bool g_hadSnapResetThisTick = false;
static uint64_t g_xyGuardSnaps = 0;
static uint64_t g_pendingReplayMasks = 0;
static int g_frameTraceLeft = 0;
static uint64_t g_lastFrameTraceMs = 0;
static bool g_frameTraceLoggedThisTick = false;

// First-person Hands + attached weapon lockstep sync & per-frame PlayerCalcView cache state
static bool g_hasFrameCamOffset = false;
static FVector g_frameCachedRawLoc = {0.0f, 0.0f, 0.0f};
static FVector g_frameAppliedOffset = {0.0f, 0.0f, 0.0f};
static bool g_pendMaskCached = false;
static FVector g_pendMaskCachedRawLoc = {0.0f, 0.0f, 0.0f};
static FVector g_pendMaskAppliedOffset = {0.0f, 0.0f, 0.0f};
static bool g_handsBaseFrameValid = false;
static FVector g_handsBaseLoc = {0.0f, 0.0f, 0.0f};
static FVector g_handsAppliedOffset = {0.0f, 0.0f, 0.0f};

// Unified post-UpdateEyeHeight vertical / crouch-snap smoothing state:
// Tracks the engine's raw post-UpdateEyeHeight camera Z (completely decoupled from our own
// exponential decay and single-frame anti-wallclip clamping) + an on-demand 2nd-order critically
// damped spring during rapid-crouch turbulence to eliminate sub-threshold +-2..5 uu sawtooth stutters!
static bool g_hasPrevRawCamZ = false;
static float g_prevRawCamZ = 0.0f;
static float g_lastFrameDt = 0.016f;
static bool g_frameZGuardChecked = false;
static bool g_hadAdjustThisTick = false;
static float g_adjustRawDeltaZ = 0.0f;

static bool g_zSpringActive = false;
static float g_zTurbTimer = 0.0f;
static float g_zSpringPos = 0.0f;
static float g_zSpringVel = 0.0f;
static float g_lastSpringOffsetZ = 0.0f;
static float g_prevResidualZ = 0.0f;
static float g_prevResidualAge = 1.0f;
static int g_zReversalCount = 0;
static float g_zReversalAge = 1.0f;
static int g_zSnapBurstCount = 0;
static float g_zSnapBurstAge = 1.0f;
static float g_zHeavyTurbTimer = 0.0f;
static float g_zHeavyBlend = 0.0f;
static bool g_hasPrevUnclippedZ = false;
static float g_prevUnclippedCamZ = 0.0f;
static uint64_t g_zSpringActivations = 0;

static void ResetXyTurbulenceState() noexcept {
    g_xyPrevImpX = 0.0f;
    g_xyPrevImpY = 0.0f;
    g_xyPrevImpAge = 1.0f;
    g_xyFlipCount = 0;
    g_xyFlipAge = 1.0f;
    g_xyTurbTimer = 0.0f;
    g_xyTurbBlend = 0.0f;
    g_xyC1Active = false;
}

static inline float ComputeEffectiveHorizontalOmega() noexcept {
    const float omegaBase = ComputeHorizontalSpringOmega();
    constexpr float kXyTurbOmega = 9.0f;
    const float targetTurb = (omegaBase < kXyTurbOmega) ? omegaBase : kXyTurbOmega;
    return omegaBase + (targetTurb - omegaBase) * g_xyTurbBlend;
}

static void TryStartFrameTrace() noexcept {
    if (!g_cfg.debugLog || !g_cfg.verboseLog) return;
    const uint64_t nowMs = GetTickCount64();
    if (g_frameTraceLeft <= 0 && (nowMs - g_lastFrameTraceMs) >= 10000) {
        g_frameTraceLeft = 30;
        g_lastFrameTraceMs = nowMs;
    }
}

static void LogFrameTraceOnce(float rawX, float rawY, float rawZ,
                              const FVector& finCam, const FRotator* camRot,
                              const FVector& applied, bool pendingReplay) noexcept {
    if (g_frameTraceLeft <= 0 || g_frameTraceLoggedThisTick ||
        !g_cfg.debugLog || !g_cfg.verboseLog) {
        return;
    }
    g_frameTraceLoggedThisTick = true;
    --g_frameTraceLeft;
    const int32_t rP = camRot ? camRot->Pitch : 0;
    const int32_t rY = camRot ? camRot->Yaw : 0;
    const int32_t rR = camRot ? camRot->Roll : 0;
    DebugLog("FrameTrace: dt=%.1fms raw=(%.2f,%.2f,%.2f) fin=(%.2f,%.2f,%.2f) rot=(%d,%d,%d) off=(%.2f,%.2f,%.2f) pend=%d xyC1=%d zH=%d",
             g_lastFrameDt * 1000.0f,
             rawX, rawY, rawZ,
             finCam.X, finCam.Y, finCam.Z,
             rP, rY, rR,
             applied.X, applied.Y, applied.Z,
             pendingReplay ? 1 : 0,
             g_xyC1Active ? 1 : 0,
             (g_zHeavyTurbTimer > 0.0f) ? 1 : 0);
}

static void RecordXyImpulseAndUpdateTurbulence(float deltaX, float deltaY) noexcept {
    const float dSq = deltaX * deltaX + deltaY * deltaY;
    if (dSq < 9.0f) return; // Ignore micro-corrections < 3 uu
    const float dot = deltaX * g_xyPrevImpX + deltaY * g_xyPrevImpY;
    if (g_xyPrevImpAge <= 0.22f && dot < -16.0f) {
        ++g_xyFlipCount;
        g_xyFlipAge = 0.0f;
        // Engage C^1 velocity-continuous turbulence filter on 2 consecutive opposing reversals
        // (A -> -B -> +C), or on the 1st opposing XY flip while vertical crouch turbulence is active!
        if (g_xyFlipCount >= 2 || (g_xyFlipCount >= 1 && g_zTurbTimer > 0.0f)) {
            if (!g_xyC1Active) {
                ++g_xyTurbActivations;
                TryStartFrameTrace();
            }
            g_xyTurbTimer = 0.45f;
            g_xyC1Active = true;
        }
    }
    g_xyPrevImpX = deltaX;
    g_xyPrevImpY = deltaY;
    g_xyPrevImpAge = 0.0f;
}

static void ApplyXyImpulseToSpring(float deltaX, float deltaY, float omegaXY) noexcept {
    g_smoothOffset.X += deltaX;
    g_smoothOffset.Y += deltaY;

    const float maxSq = g_cfg.maxSmoothDist * g_cfg.maxSmoothDist;
    const float totSq = g_smoothOffset.X * g_smoothOffset.X +
                        g_smoothOffset.Y * g_smoothOffset.Y +
                        g_smoothOffset.Z * g_smoothOffset.Z;
    if (totSq > maxSq && totSq > 0.0001f) {
        const float scale = g_cfg.maxSmoothDist / std::sqrt(totSq);
        g_smoothOffset.X *= scale;
        g_smoothOffset.Y *= scale;
        g_smoothOffset.Z *= scale;
    }

    if (!g_xyC1Active) {
        // Normal play & single corrections: strict non-overshoot velocity bounds
        ClampSpringVelNonOvershoot(g_smoothOffset.X, g_smoothVelX, omegaXY);
        ClampSpringVelNonOvershoot(g_smoothOffset.Y, g_smoothVelY, omegaXY);
    } else {
        // Rapid opposing flip turbulence: preserve C^1 velocity continuity (no hard zero slam!)
        constexpr float kMaxTurbVel = 140.0f;
        if (g_smoothVelX > kMaxTurbVel) g_smoothVelX = kMaxTurbVel;
        if (g_smoothVelX < -kMaxTurbVel) g_smoothVelX = -kMaxTurbVel;
        if (g_smoothVelY > kMaxTurbVel) g_smoothVelY = kMaxTurbVel;
        if (g_smoothVelY < -kMaxTurbVel) g_smoothVelY = -kMaxTurbVel;
    }
}

static void ResetVerticalSmoothState() noexcept {
    g_hasPrevRawCamXY = false;
    g_tickAbsorbedDeltaX = 0.0f;
    g_tickAbsorbedDeltaY = 0.0f;
    g_hadSnapResetThisTick = false;
    g_hasPrevRawCamZ = false;
    g_hadAdjustThisTick = false;
    g_adjustRawDeltaZ = 0.0f;
    g_zSpringActive = false;
    g_zTurbTimer = 0.0f;
    g_zSpringPos = 0.0f;
    g_zSpringVel = 0.0f;
    g_lastSpringOffsetZ = 0.0f;
    g_prevResidualZ = 0.0f;
    g_prevResidualAge = 1.0f;
    g_zReversalCount = 0;
    g_zReversalAge = 1.0f;
    g_zSnapBurstCount = 0;
    g_zSnapBurstAge = 1.0f;
    g_zHeavyTurbTimer = 0.0f;
    g_zHeavyBlend = 0.0f;
    g_hasPrevUnclippedZ = false;
}

static void ResetAllSmoothOffsets() noexcept {
    g_smoothOffset = {0.0f, 0.0f, 0.0f};
    g_smoothVelX = 0.0f;
    g_smoothVelY = 0.0f;
    ResetXyTurbulenceState();
}

static bool g_toggleKeyWasDown = false;
static bool g_reloadKeyWasDown = false;
static uint64_t g_lastSummaryMs = 0;
static uint64_t g_smoothCount = 0;
static uint64_t g_lastLoggedSmoothCount = 0;
static uint64_t g_lastLoggedCrouchCount = 0;
static uint64_t g_snapResetCount = 0;
static uint64_t g_wallClipHits = 0;
static uint64_t g_handsSyncCount = 0;
static uint64_t g_reticleSyncCount = 0;
static uint64_t g_scopePortalSyncCount = 0;
static uint64_t g_crouchSnapCount = 0;
static double g_sumDeltaDist = 0.0;
static float g_maxDeltaDist = 0.0f;

// ============================================================================
// Low-level safe memory & detour helpers
// ============================================================================
static inline bool IsValidPtr(const void* p) noexcept {
    return reinterpret_cast<uintptr_t>(p) >= 0x10000u;
}

static inline void* ReadPtr(const void* base, int32_t offset) noexcept {
    if (!IsValidPtr(base) || offset < 0) return nullptr;
    void* val = nullptr;
    std::memcpy(&val, static_cast<const uint8_t*>(base) + offset, sizeof(val));
    return val;
}

static inline FVector ReadVec(const void* base, int32_t offset) noexcept {
    FVector v{0.0f, 0.0f, 0.0f};
    if (!IsValidPtr(base) || offset < 0) return v;
    std::memcpy(&v, static_cast<const uint8_t*>(base) + offset, sizeof(v));
    return v;
}

static inline void WriteVec(void* base, int32_t offset, const FVector& v) noexcept {
    if (!IsValidPtr(base) || offset < 0) return;
    std::memcpy(static_cast<uint8_t*>(base) + offset, &v, sizeof(v));
}

static inline void GetRotatorAxes(const FRotator& rot, FVector& outX, FVector& outY, FVector& outZ) noexcept {
    if (g_fnRotatorGetAxes) {
        g_fnRotatorGetAxes(&rot, &outX, &outY, &outZ);
        return;
    }
    // Exact UE2 FCoords::operator/(FRotator) fallback (left-handed: +X fwd, +Y right, +Z up)
    constexpr float kRotToRad = 3.14159265358979323846f / 32768.0f;
    const float p = static_cast<float>(rot.Pitch) * kRotToRad;
    const float y = static_cast<float>(rot.Yaw) * kRotToRad;
    const float r = static_cast<float>(rot.Roll) * kRotToRad;
    const float sp = std::sin(p), cp = std::cos(p);
    const float sy = std::sin(y), cy = std::cos(y);
    const float sr = std::sin(r), cr = std::cos(r);
    outX = { cp * cy, cp * sy, sp };
    outY = { sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp };
    outZ = { -(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp };
}

static inline float ReadFloat(const void* base, int32_t offset) noexcept {
    float v = 0.0f;
    if (!IsValidPtr(base) || offset < 0) return v;
    std::memcpy(&v, static_cast<const uint8_t*>(base) + offset, sizeof(v));
    return v;
}

static inline uint8_t ReadByte(const void* base, int32_t offset) noexcept {
    uint8_t v = 0;
    if (!IsValidPtr(base) || offset < 0) return v;
    std::memcpy(&v, static_cast<const uint8_t*>(base) + offset, sizeof(v));
    return v;
}

// Verified in Engine.u Actor.ENetRole: ROLE_AutonomousProxy == 3, ROLE_Authority == 4.
// Only smooth multiplayer clients; automatically stay 100% dormant in Singleplayer & Listen-Server Host!
static inline bool IsMultiplayerClientPawn(const AActor* pawn) noexcept {
    if (!IsValidPtr(pawn)) return false;
    if (g_off.actorRole < 0) return true;
    return ReadByte(pawn, g_off.actorRole) == 3u;
}

// Measure true world Eye position (Location + EyeHeight) so StartCrouch/EndCrouch opposite shifts
// (Location.Z -= HeightAdjust, EyeHeight += HeightAdjust) cancel out to 0 instead of faking a Z jump!
static inline FVector ReadPawnEyePos(const AActor* pawn) noexcept {
    FVector loc = ReadVec(pawn, g_off.actorLoc);
    if (g_off.pawnEyeHeight >= 0) {
        loc.Z += ReadFloat(pawn, g_off.pawnEyeHeight);
    }
    return loc;
}

static inline bool ReadBoolProp(const void* base, int32_t offset, uint32_t mask) noexcept {
    if (!IsValidPtr(base) || offset < 0 || mask == 0) return false;
    uint32_t bits = 0;
    std::memcpy(&bits, static_cast<const uint8_t*>(base) + offset, sizeof(bits));
    return (bits & mask) != 0;
}

static inline float VecLenSq(const FVector& v) noexcept {
    return v.X * v.X + v.Y * v.Y + v.Z * v.Z;
}

static bool IsAddressInModule(HMODULE mod, const uint8_t* addr) noexcept {
    if (!mod || !addr) return false;
    const auto* base = reinterpret_cast<const uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const uintptr_t lo = reinterpret_cast<uintptr_t>(base);
    const uintptr_t hi = lo + nt->OptionalHeader.SizeOfImage;
    const uintptr_t p = reinterpret_cast<uintptr_t>(addr);
    return p >= lo && p < hi;
}

// Follow MSVC incremental-link thunk (E9 rel32) ONLY while target stays within the same module.
static uint8_t* ResolveLocalJumpThunk(HMODULE mod, void* proc) noexcept {
    if (!proc) return nullptr;
    auto* p = static_cast<uint8_t*>(proc);
    for (int hop = 0; hop < 4; ++hop) {
        if (p[0] == 0xE9) {
            int32_t rel = 0;
            std::memcpy(&rel, p + 1, sizeof(rel));
            uint8_t* next = p + 5 + rel;
            if (!IsAddressInModule(mod, next)) {
                break; // Do not jump into another DLL's inline hook
            }
            p = next;
        } else {
            break;
        }
    }
    return p;
}

template <typename FnPtr>
static bool InstallDetour(DetourPatch& patch, uint8_t* target, size_t stealLen, void* detourFn, FnPtr& outOrigFn) {
    if (!target || stealLen < 5 || stealLen > 12 || !detourFn) return false;
    auto* tramp = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    std::memcpy(patch.savedBytes, target, stealLen);
    std::memcpy(tramp, target, stealLen);
    tramp[stealLen] = 0xE9;
    int32_t backRel = static_cast<int32_t>((target + stealLen) - (tramp + stealLen + 5));
    std::memcpy(tramp + stealLen + 1, &backRel, sizeof(backRel));
    FlushInstructionCache(GetCurrentProcess(), tramp, stealLen + 5);

    // Publish trampoline pointer BEFORE patching target so concurrent callers never observe null.
    outOrigFn = reinterpret_cast<FnPtr>(tramp);
    MemoryBarrier();

    DWORD oldProt = 0;
    if (!VirtualProtect(target, stealLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        outOrigFn = nullptr;
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }
    target[0] = 0xE9;
    int32_t fwdRel = static_cast<int32_t>(static_cast<uint8_t*>(detourFn) - (target + 5));
    std::memcpy(target + 1, &fwdRel, sizeof(fwdRel));
    for (size_t i = 5; i < stealLen; ++i) {
        target[i] = 0x90;
    }
    DWORD dummy = 0;
    VirtualProtect(target, stealLen, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), target, stealLen);

    patch.target = target;
    patch.trampoline = tramp;
    patch.patchLen = stealLen;
    patch.chained = false;
    patch.active = true;
    return true;
}

// Atomically chain onto an existing 5-byte relative JMP (0xE9 rel32) placed by another plugin
// (e.g. msimg32.dll Swat4ReplayRec on UObject::ProcessEvent or winmm.dll Swat4MapScan on
// APlayerController::eventPlayerTick). Preserves upstream hook chains regardless of load order.
template <typename FnPtr>
static bool InstallChainedJmpDetour(DetourPatch& patch, uint8_t* target, void* detourFn, FnPtr& outOrigFn) {
    if (!target || !detourFn || target[0] != 0xE9) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(target, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }

    auto* relSlot = reinterpret_cast<volatile LONG*>(target + 1);
    const int32_t newRel = static_cast<int32_t>(static_cast<uint8_t*>(detourFn) - (target + 5));

    int32_t observedRel = 0;
    bool swapped = false;
    for (int tries = 0; tries < 16; ++tries) {
        observedRel = static_cast<int32_t>(InterlockedCompareExchange(relSlot, 0, 0));
        uint8_t* prevTarget = target + 5 + observedRel;
        if (!IsValidPtr(prevTarget)) {
            break;
        }
        // Publish upstream target BEFORE atomically replacing the rel32 displacement.
        outOrigFn = reinterpret_cast<FnPtr>(prevTarget);
        MemoryBarrier();

        const LONG prev = InterlockedCompareExchange(
            relSlot, static_cast<LONG>(newRel), static_cast<LONG>(observedRel));
        if (prev == static_cast<LONG>(observedRel)) {
            swapped = true;
            break;
        }
    }

    DWORD dummy = 0;
    VirtualProtect(target, 5, oldProt, &dummy);
    if (!swapped) {
        outOrigFn = nullptr;
        return false;
    }

    FlushInstructionCache(GetCurrentProcess(), target, 5);
    patch.savedBytes[0] = 0xE9;
    std::memcpy(patch.savedBytes + 1, &observedRel, sizeof(observedRel));
    patch.target = target;
    patch.trampoline = nullptr;
    patch.patchLen = 5;
    patch.chained = true;
    patch.active = true;
    return true;
}

static void RemoveDetour(DetourPatch& patch) {
    if (!patch.active || !patch.target) return;
    DWORD oldProt = 0;
    if (VirtualProtect(patch.target, patch.patchLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        if (patch.chained) {
            int32_t oldRel = 0;
            std::memcpy(&oldRel, patch.savedBytes + 1, sizeof(oldRel));
            InterlockedExchange(reinterpret_cast<volatile LONG*>(patch.target + 1), static_cast<LONG>(oldRel));
        } else {
            std::memcpy(patch.target, patch.savedBytes, patch.patchLen);
        }
        DWORD dummy = 0;
        VirtualProtect(patch.target, patch.patchLen, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), patch.target, patch.patchLen);
    }
    if (patch.trampoline) {
        VirtualFree(patch.trampoline, 0, MEM_RELEASE);
        patch.trampoline = nullptr;
    }
    patch.chained = false;
    patch.active = false;
}

// ============================================================================
// UE2 Runtime Reflection Helpers
// ============================================================================
static bool FindPropertyInClass(UClass* startClass, const wchar_t* propName,
                                int32_t& outOffset, uint32_t* outBitMask = nullptr) {
    if (!IsValidPtr(startClass) || !propName || !g_fnGetName || !g_fnIsA || !g_fnUPropertyStaticClass) {
        return false;
    }
    UClass* clsProp = g_fnUPropertyStaticClass();
    UClass* clsBool = g_fnUBoolPropertyStaticClass ? g_fnUBoolPropertyStaticClass() : nullptr;
    if (!IsValidPtr(clsProp)) return false;

    UObject* curStruct = reinterpret_cast<UObject*>(startClass);
    for (int depth = 0; depth < 32 && IsValidPtr(curStruct); ++depth) {
        UObject* field = static_cast<UObject*>(ReadPtr(curStruct, kOff_UStruct_Children));
        for (int steps = 0; steps < 4096 && IsValidPtr(field); ++steps) {
            if (g_fnIsA(field, clsProp)) {
                const wchar_t* name = g_fnGetName(field);
                if (name && _wcsicmp(name, propName) == 0) {
                    int32_t off = -1;
                    std::memcpy(&off, reinterpret_cast<const uint8_t*>(field) + kOff_UProperty_Offset, sizeof(off));
                    if (off >= 0 && off < 0x4000) {
                        outOffset = off;
                        if (outBitMask) {
                            uint32_t mask = 0;
                            if (IsValidPtr(clsBool) && g_fnIsA(field, clsBool)) {
                                std::memcpy(&mask, reinterpret_cast<const uint8_t*>(field) + kOff_UBoolProperty_BitMask, sizeof(mask));
                            }
                            *outBitMask = mask;
                        }
                        return true;
                    }
                }
            }
            field = static_cast<UObject*>(ReadPtr(field, kOff_UField_Next));
        }
        curStruct = static_cast<UObject*>(ReadPtr(curStruct, kOff_UField_SuperField));
    }
    return false;
}

static UFunction* FindUFunctionByName(UObject* obj, const wchar_t* name) {
    if (!IsValidPtr(obj) || !name || !g_fnFNameCtor || !g_fnFindFunction) return nullptr;
    FName fnName{0};
    g_fnFNameCtor(&fnName, name, 0 /* FNAME_Find */);
    if (fnName.Index == 0) return nullptr;
    // global=1 resolves class-level function regardless of current UnrealScript state
    UFunction* fn = g_fnFindFunction(obj, fnName, 1);
    if (!fn) fn = g_fnFindFunction(obj, fnName, 0);
    return fn;
}

static int32_t FindFNameIndex(const wchar_t* name) {
    if (!name || !g_fnFNameCtor) return 0;
    FName fnName{0};
    g_fnFNameCtor(&fnName, name, 0 /* FNAME_Find */);
    return fnName.Index;
}

static void EnsureOffsetsResolved(APlayerController* pc) {
    if (g_off.valid || !IsValidPtr(pc) || !g_fnGetClass) return;
    UClass* pcCls = g_fnGetClass(reinterpret_cast<const UObject*>(pc));
    if (!IsValidPtr(pcCls)) return;

    ResolvedOffsets r{};
    bool okPawn = FindPropertyInClass(pcCls, L"Pawn", r.pcPawn);
    bool okUpd = FindPropertyInClass(pcCls, L"bUpdatePosition", r.pcUpdatePosOff, &r.pcUpdatePosMask);
    bool okBeh = FindPropertyInClass(pcCls, L"bBehindView", r.pcBehindViewOff, &r.pcBehindViewMask);
    int32_t pingOff = -1;
    bool okPing = FindPropertyInClass(pcCls, L"ExactPing", pingOff);
    if (okPing) r.pcExactPing = pingOff;
    int32_t fovOff = -1;
    bool okFov = FindPropertyInClass(pcCls, L"FovAngle", fovOff);
    if (okFov) r.pcFovAngle = fovOff;
    int32_t locOff = 0x174;
    bool okLoc = FindPropertyInClass(pcCls, L"Location", locOff);
    if (okLoc) r.actorLoc = locOff;
    int32_t velOff = -1;
    bool okVel = FindPropertyInClass(pcCls, L"Velocity", velOff);
    if (okVel) r.actorVel = velOff;
    int32_t xLvlOff = 0xB0;
    bool okXLvl = FindPropertyInClass(pcCls, L"XLevel", xLvlOff);
    if (okXLvl) r.actorXLevel = xLvlOff;
    int32_t roleOff = -1;
    bool okRole = FindPropertyInClass(pcCls, L"Role", roleOff);
    if (okRole) r.actorRole = roleOff;
    bool okHid = FindPropertyInClass(pcCls, L"bHidden", r.actorHiddenOff, &r.actorHiddenMask);
    bool okDel = FindPropertyInClass(pcCls, L"bDeleteMe", r.actorDeleteMeOff, &r.actorDeleteMeMask);

    r.valid = okPawn && okUpd && r.pcUpdatePosMask != 0;
    g_off = r;

    const wchar_t* clsName = g_fnGetName ? g_fnGetName(reinterpret_cast<const UObject*>(pcCls)) : L"?";
    DebugLog("Resolved UE2 offsets on %ls: valid=%d Pawn=0x%X bUpdatePos=0x%X(mask=0x%X) bBehindView=0x%X(mask=0x%X,ok=%d) ExactPing=0x%X(ok=%d) FovAngle=0x%X(ok=%d) Role=0x%X(ok=%d) Location=0x%X(ok=%d) Velocity=0x%X(ok=%d) XLevel=0x%X(ok=%d) bHidden=0x%X(ok=%d) bDeleteMe=0x%X(ok=%d)",
             clsName ? clsName : L"?", r.valid ? 1 : 0,
             r.pcPawn, r.pcUpdatePosOff, r.pcUpdatePosMask,
             r.pcBehindViewOff, r.pcBehindViewMask, okBeh ? 1 : 0,
             r.pcExactPing, okPing ? 1 : 0,
             r.pcFovAngle, okFov ? 1 : 0,
             r.actorRole, okRole ? 1 : 0,
             r.actorLoc, okLoc ? 1 : 0, r.actorVel, okVel ? 1 : 0, r.actorXLevel, okXLvl ? 1 : 0,
             r.actorHiddenOff, okHid ? 1 : 0, r.actorDeleteMeOff, okDel ? 1 : 0);
}

static void EnsurePawnOffsetsResolved(AActor* pawn) {
    if (g_off.pawnOffsetsAttempted || !IsValidPtr(pawn) || !g_fnGetClass) return;
    g_off.pawnOffsetsAttempted = true;
    UClass* pawnCls = g_fnGetClass(reinterpret_cast<const UObject*>(pawn));
    if (!IsValidPtr(pawnCls)) return;

    int32_t handsOff = -1;
    bool okHands = FindPropertyInClass(pawnCls, L"Hands", handsOff);
    if (okHands) {
        g_off.pawnHands = handsOff;
    }
    int32_t eyeOff = 0x4D0;
    bool okEye = FindPropertyInClass(pawnCls, L"EyeHeight", eyeOff);
    if (okEye) {
        g_off.pawnEyeHeight = eyeOff;
    }
    int32_t actItemOff = -1;
    bool okActItem = FindPropertyInClass(pawnCls, L"ActiveItem", actItemOff);
    if (okActItem) {
        g_off.pawnActiveItem = actItemOff;
    }
    const wchar_t* clsName = g_fnGetName ? g_fnGetName(reinterpret_cast<const UObject*>(pawnCls)) : L"?";
    DebugLog("Resolved Pawn offsets on %ls: Hands=0x%X(ok=%d) EyeHeight=0x%X(ok=%d) ActiveItem=0x%X(ok=%d) FarMoveActor=%p",
             clsName ? clsName : L"?", g_off.pawnHands, okHands ? 1 : 0,
             g_off.pawnEyeHeight, okEye ? 1 : 0,
             g_off.pawnActiveItem, okActItem ? 1 : 0,
             reinterpret_cast<void*>(g_fnFarMoveActor));
}

static const WeaponMetaEntry* ResolveWeaponMeta(UObject* item) {
    if (!IsValidPtr(item) || !g_fnGetClass) return nullptr;
    UClass* itemCls = g_fnGetClass(item);
    if (!IsValidPtr(itemCls)) return nullptr;

    for (size_t i = 0; i < g_weaponMetaCount; ++i) {
        if (g_weaponMetaCache[i].cls == itemCls) {
            return &g_weaponMetaCache[i];
        }
    }

    WeaponMetaEntry entry{};
    entry.cls = itemCls;
    int32_t srOff = -1;
    if (FindPropertyInClass(itemCls, L"SceneReticle", srOff)) {
        entry.sceneReticleOff = srOff;
    }
    int32_t tmpOff = -1;
    entry.hasScopePortal = FindPropertyInClass(itemCls, L"ScopeScreen", tmpOff) ||
                           FindPropertyInClass(itemCls, L"PIPScreen", tmpOff);

    size_t slot = (g_weaponMetaCount < kMaxWeaponMetaCache)
        ? g_weaponMetaCount++
        : (kMaxWeaponMetaCache - 1);
    g_weaponMetaCache[slot] = entry;

    if (entry.sceneReticleOff >= 0 || entry.hasScopePortal) {
        const wchar_t* clsName = g_fnGetName ? g_fnGetName(reinterpret_cast<const UObject*>(itemCls)) : L"?";
        DebugLog("Resolved weapon scope metadata on %ls: SceneReticle=0x%X hasScopePortal=%d",
                 clsName ? clsName : L"?", entry.sceneReticleOff, entry.hasScopePortal ? 1 : 0);
    }
    return &g_weaponMetaCache[slot];
}

static void EnsureReticleOffsetsResolved(AActor* reticle) {
    if (!IsValidPtr(reticle) || !g_fnGetClass) return;
    UClass* retCls = g_fnGetClass(reinterpret_cast<const UObject*>(reticle));
    if (!IsValidPtr(retCls)) return;
    if (g_retOff.attempted && g_retOff.cls == retCls) return;

    ReticleOffsets r{};
    r.cls = retCls;
    r.attempted = true;
    const bool okAim   = FindPropertyInClass(retCls, L"bScreenAim", r.bScreenAimOff, &r.bScreenAimMask);
    const bool okX     = FindPropertyInClass(retCls, L"ScreenX", r.screenX);
    const bool okY     = FindPropertyInClass(retCls, L"ScreenY", r.screenY);
    const bool okSize  = FindPropertyInClass(retCls, L"ScreenSize", r.screenSize);
    const bool okClipX = FindPropertyInClass(retCls, L"ScreenClipX", r.screenClipX);
    const bool okClipY = FindPropertyInClass(retCls, L"ScreenClipY", r.screenClipY);
    r.valid = okAim && r.bScreenAimMask != 0 && okX && okY && okSize && okClipX && okClipY;
    g_retOff = r;

    const wchar_t* clsName = g_fnGetName ? g_fnGetName(reinterpret_cast<const UObject*>(retCls)) : L"?";
    DebugLog("Resolved FRTE reticle offsets on %ls: valid=%d bScreenAim=0x%X(mask=0x%X) ScreenX=0x%X ScreenY=0x%X ScreenSize=0x%X ClipX=0x%X ClipY=0x%X",
             clsName ? clsName : L"?", r.valid ? 1 : 0,
             r.bScreenAimOff, r.bScreenAimMask,
             r.screenX, r.screenY, r.screenSize, r.screenClipX, r.screenClipY);
}

static FVector GetCurrentFrameAppliedOffset() noexcept {
    const FVector fallbackOff{
        g_smoothOffset.X,
        g_smoothOffset.Y,
        (g_cfg.smoothVertical && g_zSpringActive) ? g_lastSpringOffsetZ : g_smoothOffset.Z
    };
    const bool usePend = (g_pendMaskCached && g_hasPreAdjust && g_preAdjustPawn == g_lastPawn &&
                          IsValidPtr(g_localPC) &&
                          ReadBoolProp(g_localPC, g_off.pcUpdatePosOff, g_off.pcUpdatePosMask));
    return usePend
        ? g_pendMaskAppliedOffset
        : (g_hasFrameCamOffset ? g_frameAppliedOffset : fallbackOff);
}

// Synchronize FRTE's 3D scene ADS reticle layer (FRTEADSReticle / ActiveItem.SceneReticle) directly
// to the exact final smoothed & anti-wallclipped camera pose right before FLevelSceneNode::Render.
// In FRTE, FRTEADSReticle::PlaceOnCamera() calls PC.PlayerCalcView() from UnrealScript (bypassing
// C++ eventPlayerCalcView) and runs during Level::Tick before the final frame smoothing offset is
// computed. Because the sprite sits at ViewDistance = 12.0 uu, even a 1-2 uu mismatch makes the
// reticle fly wildly out of the optic housing. Mirroring PlaceOnCamera() with the final smoothed
// camera pose keeps camera, weapon/Hands, and reticle 100% locked together at sub-pixel precision.
static void SyncFrteSceneReticle(
    APlayerController* pc, AActor* pawn, const FVector& camLoc, const FRotator* camRot)
{
    if (!IsValidPtr(pc) || !IsValidPtr(pawn) || !camRot || !g_fnFarMoveActor) return;
    if (g_off.pawnActiveItem < 0) return;

    UObject* activeItem = static_cast<UObject*>(ReadPtr(pawn, g_off.pawnActiveItem));
    if (!IsValidPtr(activeItem)) {
        g_localActiveItem = nullptr;
        g_localActiveItemHasScopePortal = false;
        return;
    }

    const WeaponMetaEntry* meta = ResolveWeaponMeta(activeItem);
    g_localActiveItem = activeItem;
    g_localActiveItemHasScopePortal = (meta && meta->hasScopePortal);
    if (!meta || meta->sceneReticleOff < 0) return;

    AActor* reticle = static_cast<AActor*>(ReadPtr(activeItem, meta->sceneReticleOff));
    if (!IsValidPtr(reticle)) return;

    if (!g_retOff.attempted || (g_fnGetClass && g_fnGetClass(reinterpret_cast<const UObject*>(reticle)) != g_retOff.cls)) {
        EnsureReticleOffsetsResolved(reticle);
    }
    if (!g_retOff.valid) return;

    // Never touch a destroyed, hidden, or inactive reticle actor (never unhide it).
    if (g_off.actorDeleteMeOff >= 0 && g_off.actorDeleteMeMask != 0 &&
        ReadBoolProp(reticle, g_off.actorDeleteMeOff, g_off.actorDeleteMeMask)) {
        return;
    }
    if (g_off.actorHiddenOff >= 0 && g_off.actorHiddenMask != 0 &&
        ReadBoolProp(reticle, g_off.actorHiddenOff, g_off.actorHiddenMask)) {
        return;
    }
    if (!ReadBoolProp(reticle, g_retOff.bScreenAimOff, g_retOff.bScreenAimMask)) {
        return;
    }

    const float screenX     = ReadFloat(reticle, g_retOff.screenX);
    const float screenY     = ReadFloat(reticle, g_retOff.screenY);
    const float screenSize  = ReadFloat(reticle, g_retOff.screenSize);
    const float screenClipX = ReadFloat(reticle, g_retOff.screenClipX);
    const float screenClipY = ReadFloat(reticle, g_retOff.screenClipY);
    if (!(screenSize >= 1.0f && screenClipX >= 8.0f && screenClipY >= 8.0f) ||
        !std::isfinite(screenX) || !std::isfinite(screenY)) {
        return;
    }

    float fov = (g_off.pcFovAngle >= 0) ? ReadFloat(pc, g_off.pcFovAngle) : 85.0f;
    if (!(fov >= 10.0f && fov < 179.0f)) {
        fov = 85.0f;
    }

    FVector forward{}, right{}, up{};
    GetRotatorAxes(*camRot, forward, right, up);

    constexpr float kViewDistance = 12.0f;
    constexpr float kPiOver360 = 3.14159265358979323846f / 360.0f;
    const float visibleW = 2.0f * kViewDistance * std::tan(fov * kPiOver360);
    const float unitsPerPixel = visibleW / screenClipX;
    const float offRight = (screenX - screenClipX * 0.5f) * unitsPerPixel;
    const float offUp    = (screenY - screenClipY * 0.5f) * unitsPerPixel;

    const FVector target{
        camLoc.X + forward.X * kViewDistance + right.X * offRight - up.X * offUp,
        camLoc.Y + forward.Y * kViewDistance + right.Y * offRight - up.Y * offUp,
        camLoc.Z + forward.Z * kViewDistance + right.Z * offRight - up.Z * offUp
    };
    if (!std::isfinite(target.X) || !std::isfinite(target.Y) || !std::isfinite(target.Z)) {
        return;
    }

    const FVector curLoc = ReadVec(reticle, g_off.actorLoc);
    const FVector diff{ target.X - curLoc.X, target.Y - curLoc.Y, target.Z - curLoc.Z };
    if (VecLenSq(diff) <= 0.000001f) {
        return;
    }

    ULevel* xLevel = static_cast<ULevel*>(ReadPtr(reticle, g_off.actorXLevel));
    if (!IsValidPtr(xLevel)) return;

    g_fnFarMoveActor(xLevel, reticle, target, 0 /* bTest */, 1 /* bNoCheck */, 0 /* bAttachedMove */);
    ++g_reticleSyncCount;
}

static void SyncHandsToOffset(AActor* hands, const FVector& offset) {
    if (!IsValidPtr(hands) || !g_handsBaseFrameValid || !g_fnFarMoveActor) return;
    const FVector diff{
        offset.X - g_handsAppliedOffset.X,
        offset.Y - g_handsAppliedOffset.Y,
        offset.Z - g_handsAppliedOffset.Z
    };
    if (VecLenSq(diff) <= 0.0001f) return;

    ULevel* xLevel = static_cast<ULevel*>(ReadPtr(hands, g_off.actorXLevel));
    if (!IsValidPtr(xLevel)) return;

    const FVector target{
        g_handsBaseLoc.X + offset.X,
        g_handsBaseLoc.Y + offset.Y,
        g_handsBaseLoc.Z + offset.Z
    };
    g_fnFarMoveActor(xLevel, hands, target, 0 /* bTest */, 1 /* bNoCheck */, 0 /* bAttachedMove */);
    g_handsAppliedOffset = offset;
    if (VecLenSq(offset) > 0.01f) {
        ++g_handsSyncCount;
    }
}

static void BindLocalPlayerController(APlayerController* pc) {
    g_localPC = pc;
    g_lastPawn = nullptr;
    g_localHands = nullptr;
    g_localActiveItem = nullptr;
    g_localActiveItemHasScopePortal = false;
    g_inWeaponScopePortal = false;
    g_retOff = {};
    g_weaponMetaCount = 0;
    g_hasPreAdjust = false;
    g_preAdjustPawn = nullptr;
    ResetAllSmoothOffsets();
    g_hasFrameCamOffset = false;
    g_frameCachedRawLoc = {0.0f, 0.0f, 0.0f};
    g_pendMaskCached = false;
    g_pendMaskCachedRawLoc = {0.0f, 0.0f, 0.0f};
    g_pendMaskAppliedOffset = {0.0f, 0.0f, 0.0f};
    g_frameTraceLoggedThisTick = false;
    g_handsBaseFrameValid = false;
    g_frameAppliedOffset = {0.0f, 0.0f, 0.0f};
    g_handsAppliedOffset = {0.0f, 0.0f, 0.0f};
    g_frameZGuardChecked = false;
    ResetVerticalSmoothState();
    g_hasFilteredPing = false;
    g_filteredPingMs = 0.0f;
    g_activeSmoothTimeMs = g_cfg.smoothTimeMs;

    UObject* pcObj = reinterpret_cast<UObject*>(pc);
    g_fnClientUpdatePos = FindUFunctionByName(pcObj, L"ClientUpdatePosition");
    g_fnClientMessage = FindUFunctionByName(pcObj, L"ClientMessage");
    g_fnGetHUDPage = FindUFunctionByName(pcObj, L"GetHUDPage");
    g_adjustNameIdx[0] = FindFNameIndex(L"ClientAdjustPosition");
    g_adjustNameIdx[1] = FindFNameIndex(L"ShortClientAdjustPosition");
    g_adjustNameIdx[2] = FindFNameIndex(L"VeryShortClientAdjustPosition");
    g_adjustNameIdx[3] = FindFNameIndex(L"LongClientAdjustPosition");
    g_eventTypeNameIdx = FindFNameIndex(L"Event");
    g_onMessageNameIdx = FindFNameIndex(L"onMessage");
    g_renderTextureNameIdx = FindFNameIndex(L"RenderTexture");

    // Resolve HUDPage on the live PlayerController class (absent on SwatEntryPlayerController,
    // present on SwatGamePlayerController once inside a match!)
    g_off.pcHudPage = -1;
    if (g_fnGetClass) {
        UClass* pcCls = g_fnGetClass(pcObj);
        if (IsValidPtr(pcCls)) {
            int32_t hudOff = -1;
            if (FindPropertyInClass(pcCls, L"HUDPage", hudOff)) {
                g_off.pcHudPage = hudOff;
            }
        }
    }

    DebugLog("Bound local PC=%p (ClientUpdatePos=%p AdjustFNameIdx=[%d,%d,%d,%d] onMessageIdx=%d HUDPage=0x%X GetHUDPage=%p)",
             pc, g_fnClientUpdatePos,
             g_adjustNameIdx[0], g_adjustNameIdx[1], g_adjustNameIdx[2], g_adjustNameIdx[3],
             g_onMessageNameIdx, g_off.pcHudPage, g_fnGetHUDPage);
}

static void SendHudChatText(APlayerController* pc, const wchar_t* text) {
    if (!g_cfg.showToggleHint || !IsValidPtr(pc) || !text || !g_origProcessEvent ||
        !g_fnFStringCtorW || !g_fnFStringDtor) {
        return;
    }

    // Primary path (works in BOTH multiplayer and singleplayer!):
    // SwatGamePlayerController.ClientMessage has FUNC_Net without FUNC_Simulated, so UE2 drops local calls
    // on multiplayer clients. Instead, resolve HUDPage -> ChatPanel -> SwatChatPanel.AddChat (pure local UI!).
    UObject* hudPage = (g_off.pcHudPage >= 0) ? static_cast<UObject*>(ReadPtr(pc, g_off.pcHudPage)) : nullptr;
    if (!IsValidPtr(hudPage) && IsValidPtr(g_fnGetHUDPage)) {
        struct GetHudPageParms {
            UObject* ReturnValue;
            uint8_t pad[12];
        };
        GetHudPageParms hpParms{};
        g_origProcessEvent(reinterpret_cast<UObject*>(pc), g_fnGetHUDPage, &hpParms, nullptr);
        hudPage = hpParms.ReturnValue;
        if (!IsValidPtr(hudPage) && g_off.pcHudPage >= 0) {
            hudPage = static_cast<UObject*>(ReadPtr(pc, g_off.pcHudPage));
        }
    }

    if (IsValidPtr(hudPage)) {
        if (g_off.hudChatPanel < 0 && g_fnGetClass) {
            UClass* hudCls = g_fnGetClass(hudPage);
            if (IsValidPtr(hudCls)) {
                int32_t cpOff = -1;
                if (FindPropertyInClass(hudCls, L"ChatPanel", cpOff)) {
                    g_off.hudChatPanel = cpOff;
                    DebugLog("Resolved HUDPage::ChatPanel=0x%X", cpOff);
                }
            }
        }
        UObject* chatPanel = (g_off.hudChatPanel >= 0) ? static_cast<UObject*>(ReadPtr(hudPage, g_off.hudChatPanel)) : nullptr;
        if (IsValidPtr(chatPanel)) {
            UFunction* fnAddChat = FindUFunctionByName(chatPanel, L"AddChat");
            if (IsValidPtr(fnAddChat)) {
                struct AddChatParms {
                    FString NewText;
                    uint32_t newIsChat;
                    uint8_t pad[16];
                };
                AddChatParms parms{};
                g_fnFStringCtorW(&parms.NewText, text);
                parms.newIsChat = 1u;
                g_origProcessEvent(chatPanel, fnAddChat, &parms, nullptr);
                g_fnFStringDtor(&parms.NewText);
                return;
            }
        }
    }

    // Fallback (e.g. non-HUD menu or singleplayer authority)
    if (IsValidPtr(g_fnClientMessage)) {
        struct ClientMessageParms {
            FString S;
            FName Type;
        };
        ClientMessageParms parms{};
        g_fnFStringCtorW(&parms.S, text);
        parms.Type.Index = g_eventTypeNameIdx;
        g_origProcessEvent(reinterpret_cast<UObject*>(pc), g_fnClientMessage, &parms, nullptr);
        g_fnFStringDtor(&parms.S);
    }
}

static void SendHudToggleMessage(APlayerController* pc, bool enabled) {
    wchar_t text[160] = {};
    if (enabled) {
        if (g_cfg.autoSmooth && g_hasFilteredPing) {
            std::swprintf(text, 160, L"[c=66ff99][Swat4Smooth] ON (Auto %.0fms | Ping %.0fms)",
                          g_activeSmoothTimeMs, g_filteredPingMs);
        } else if (g_cfg.autoSmooth) {
            std::swprintf(text, 160, L"[c=66ff99][Swat4Smooth] ON (Auto %.0fms)", g_activeSmoothTimeMs);
        } else {
            std::swprintf(text, 160, L"[c=66ff99][Swat4Smooth] ON (Fixed %.0fms)", g_activeSmoothTimeMs);
        }
    } else {
        std::swprintf(text, 160, L"[c=ffaa55][Swat4Smooth] OFF");
    }
    SendHudChatText(pc, text);
}

static void SendHudReloadMessage(APlayerController* pc) {
    wchar_t text[160] = {};
    if (!g_enabled) {
        std::swprintf(text, 160, L"[c=66ccff][Swat4Smooth] INI Reloaded: OFF");
    } else if (g_cfg.autoSmooth && g_hasFilteredPing) {
        std::swprintf(text, 160, L"[c=66ccff][Swat4Smooth] INI Reloaded: Auto %.0fms [%.0f..%.0f] (Ping %.0fms)",
                      g_activeSmoothTimeMs, g_cfg.autoMinMs, g_cfg.autoMaxMs, g_filteredPingMs);
    } else if (g_cfg.autoSmooth) {
        std::swprintf(text, 160, L"[c=66ccff][Swat4Smooth] INI Reloaded: Auto [%.0f..%.0fms]",
                      g_cfg.autoMinMs, g_cfg.autoMaxMs);
    } else {
        std::swprintf(text, 160, L"[c=66ccff][Swat4Smooth] INI Reloaded: Fixed %.0fms", g_activeSmoothTimeMs);
    }
    SendHudChatText(pc, text);
}

static bool IsCurrentProcessForeground() noexcept {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD fgPid = 0;
    GetWindowThreadProcessId(fg, &fgPid);
    return fgPid == GetCurrentProcessId();
}

// ============================================================================
// Hooked UE2 Functions (__fastcall with dummy EDX == 32-bit MSVC __thiscall)
// ============================================================================
static void __fastcall Hooked_ProcessEvent(UObject* self, void* /*edx*/, UFunction* fn, void* parms, void* result) {
    if (IsValidPtr(fn) && g_enabled && g_off.valid) {
        if (self == reinterpret_cast<UObject*>(g_localPC)) {
            // Match by interned FName::Index (+0x20) — handles all state-specific overrides
            // (e.g. state-scoped LongClientAdjustPosition) in O(1) with zero string comparisons!
            int32_t fnNameIdx = 0;
            std::memcpy(&fnNameIdx, reinterpret_cast<const uint8_t*>(fn) + kOff_UObject_Name, sizeof(fnNameIdx));
            const bool isAdjustRpc = (fnNameIdx != 0) &&
                                     (fnNameIdx == g_adjustNameIdx[0] || fnNameIdx == g_adjustNameIdx[1] ||
                                      fnNameIdx == g_adjustNameIdx[2] || fnNameIdx == g_adjustNameIdx[3]);
            if (isAdjustRpc && !g_hasPreAdjust) {
                AActor* pawn = static_cast<AActor*>(ReadPtr(g_localPC, g_off.pcPawn));
                if (IsValidPtr(pawn) && pawn == g_lastPawn) {
                    g_preAdjustLoc = ReadPawnEyePos(pawn);
                    g_preAdjustPawn = pawn;
                    g_hasPreAdjust = true;
                    g_pendMaskCached = false;
                }
            }
        } else if (self == reinterpret_cast<UObject*>(g_localHands) && IsValidPtr(g_localHands) && g_onMessageNameIdx != 0) {
            int32_t fnNameIdx = 0;
            std::memcpy(&fnNameIdx, reinterpret_cast<const uint8_t*>(fn) + kOff_UObject_Name, sizeof(fnNameIdx));
            if (fnNameIdx == g_onMessageNameIdx) {
                // Hands::onMessage(MessagePreRender) -> UpdateHandsForRendering() computes weapon
                // target from un-smoothed Pawn.Location and blends ViewInertia against Hands->Location.
                // 1) Pre-align Hands->Location to (VisH_{N-1} - targetOff_N) before calling original so
                //    ViewInertia sees ONLY smooth visual camera motion (zero server-snap weapon kick and
                //    zero high-FPS double-offset drift between the weapon optic housing and reticle!).
                // 2) After original sets NewLocation, lockstep-shift Hands (+ bone-attached weapon) by
                //    the exact same camera smoothing offset via FarMoveActor.
                AActor* hands = g_localHands;
                const bool isBehind = (g_off.pcBehindViewOff >= 0 && g_off.pcBehindViewMask != 0 &&
                                       IsValidPtr(g_localPC) &&
                                       ReadBoolProp(g_localPC, g_off.pcBehindViewOff, g_off.pcBehindViewMask));
                const bool shouldSmooth = (!isBehind && IsMultiplayerClientPawn(g_lastPawn));
                const FVector targetOff = shouldSmooth ? GetCurrentFrameAppliedOffset() : FVector{0.0f, 0.0f, 0.0f};
                const bool hasOff = shouldSmooth && (VecLenSq(targetOff) > 0.0001f);

                if (hasOff) {
                    const FVector prevVisLoc = ReadVec(hands, g_off.actorLoc);
                    const FVector alignedPrev{
                        prevVisLoc.X - targetOff.X,
                        prevVisLoc.Y - targetOff.Y,
                        prevVisLoc.Z - targetOff.Z
                    };
                    WriteVec(hands, g_off.actorLoc, alignedPrev);
                }

                g_origProcessEvent(self, fn, parms, result);

                g_handsBaseLoc = ReadVec(hands, g_off.actorLoc);
                g_handsBaseFrameValid = true;
                g_handsAppliedOffset = {0.0f, 0.0f, 0.0f};

                if (hasOff) {
                    SyncHandsToOffset(hands, targetOff);
                }
                return;
            }
        } else if (self == g_localActiveItem && IsValidPtr(g_localActiveItem) &&
                   g_localActiveItemHasScopePortal && g_origScriptedPortalCtor && g_renderTextureNameIdx != 0) {
            int32_t fnNameIdx = 0;
            std::memcpy(&fnNameIdx, reinterpret_cast<const uint8_t*>(fn) + kOff_UObject_Name, sizeof(fnNameIdx));
            if (fnNameIdx == g_renderTextureNameIdx) {
                const bool prevInPortal = g_inWeaponScopePortal;
                g_inWeaponScopePortal = true;
                g_origProcessEvent(self, fn, parms, result);
                g_inWeaponScopePortal = prevInPortal;
                return;
            }
        }
    }
    g_origProcessEvent(self, fn, parms, result);
}

static void* __fastcall Hooked_FScriptedPortalSceneNodeCtor(
    void* self, void* /*edx*/,
    void* viewport, void* renderTarget, AActor* camActor,
    FVector camLoc, FRotator camRot, float fov)
{
    if (g_inWeaponScopePortal && g_enabled && g_off.valid &&
        IsValidPtr(g_localPC) && camActor == reinterpret_cast<AActor*>(g_localPC) &&
        IsMultiplayerClientPawn(g_lastPawn)) {
        const bool isBehind = (g_off.pcBehindViewOff >= 0 && g_off.pcBehindViewMask != 0 &&
                               ReadBoolProp(g_localPC, g_off.pcBehindViewOff, g_off.pcBehindViewMask));
        if (!isBehind) {
            const FVector off = GetCurrentFrameAppliedOffset();
            if (VecLenSq(off) > 0.0001f) {
                camLoc.X += off.X;
                camLoc.Y += off.Y;
                camLoc.Z += off.Z;
                ++g_scopePortalSyncCount;
            }
        }
    }
    return g_origScriptedPortalCtor(self, viewport, renderTarget, camActor, camLoc, camRot, fov);
}

static void EnsureRuntimeConfigLoaded() {
    if (g_configLoaded) return;
    g_configLoaded = true;
    g_cfg = LoadSmoothConfig(false);
    g_enabled = g_cfg.enabled;
    g_activeSmoothTimeMs = g_cfg.smoothTimeMs;
    DebugLog("Config loaded: Enabled=%d AutoSmooth=%d[%.0f..%.0fms] SmoothTimeMs=%.1f MaxSmoothDist=%.1f MinSmoothDist=%.2f AntiWallClip=%d WallClipExtent=%.1f SmoothVertical=%d ToggleVK=0x%02X ReloadVK=0x%02X",
             g_cfg.enabled ? 1 : 0, g_cfg.autoSmooth ? 1 : 0, g_cfg.autoMinMs, g_cfg.autoMaxMs,
             g_cfg.smoothTimeMs, g_cfg.maxSmoothDist, g_cfg.minSmoothDist,
             g_cfg.antiWallClip ? 1 : 0, g_cfg.wallClipExtent,
             g_cfg.smoothVertical ? 1 : 0, g_cfg.toggleVk, g_cfg.reloadVk);
    DebugLog("UE2 smoothing hooks active! PE=%p(%u%s) PT=%p(%u%s) PCV=%p(%u%s) SP=%p(%u%s) SingleLineCheck=%p GetAxes=%p",
             g_installedPE, (unsigned)g_installedPELen, g_installedPEChained ? ",chain" : "",
             g_installedPT, (unsigned)g_installedPTLen, g_installedPTChained ? ",chain" : "",
             g_installedPCV, (unsigned)g_installedPCVLen, g_installedPCVChained ? ",chain" : "",
             g_installedSP, (unsigned)g_installedSPLen, g_installedSPChained ? ",chain" : "",
             reinterpret_cast<void*>(g_fnSingleLineCheck),
             reinterpret_cast<void*>(g_fnRotatorGetAxes));
    FlushDebugLog();
}

static FVector ApplyAntiWallClip(ULevel* xLevel, AActor* pawn, const FVector& start, FVector applied) {
    if (!g_cfg.antiWallClip || !g_fnSingleLineCheck || !IsValidPtr(xLevel)) {
        return applied;
    }
    const FVector desired{ start.X + applied.X, start.Y + applied.Y, start.Z + applied.Z };
    const FVector extent{ g_cfg.wallClipExtent, g_cfg.wallClipExtent, g_cfg.wallClipExtent };
    FCheckResult hit{};
    hit.Time = 1.0f;

    const int32_t isClear = g_fnSingleLineCheck(
        xLevel, &hit, pawn, &desired, &start, kTraceFlagsAntiWallClip, extent);
    if (isClear != 0 || hit.Time >= 1.0f) {
        return applied;
    }

    ++g_wallClipHits;

    // IMPORTANT: Never overwrite g_smoothOffset here! Only clamp this single frame's rendered offset.
    // Permanently zeroing g_smoothOffset breaks opposite-sign oscillation cancellation and causes violent snaps.
    const float nLenSq = VecLenSq(hit.Normal);

    // If start point is merely grazing wall skin (Time ~ 0) while offset moves away or parallel, do not block it.
    if (hit.Time <= 0.001f && nLenSq > 0.25f) {
        const float dotN = applied.X * hit.Normal.X + applied.Y * hit.Normal.Y + applied.Z * hit.Normal.Z;
        if (dotN >= 0.0f) {
            return applied;
        }
    }

    float t = hit.Time - 0.03f;
    if (t < 0.0f) t = 0.0f;
    const FVector safe{ applied.X * t, applied.Y * t, applied.Z * t };

    // Wall-plane sliding: project the remaining offset onto the tangent plane of the static wall
    // so parallel horizontal motion AND vertical Z crouch smoothing continue gliding smoothly!
    if (nLenSq > 0.25f) {
        const float invN = 1.0f / std::sqrt(nLenSq);
        const FVector n{ hit.Normal.X * invN, hit.Normal.Y * invN, hit.Normal.Z * invN };
        const FVector rem{ applied.X - safe.X, applied.Y - safe.Y, applied.Z - safe.Z };
        const float intoWall = rem.X * n.X + rem.Y * n.Y + rem.Z * n.Z;
        if (intoWall < 0.0f) {
            const FVector slideDelta{
                rem.X - n.X * intoWall,
                rem.Y - n.Y * intoWall,
                rem.Z - n.Z * intoWall
            };
            if (VecLenSq(slideDelta) > 0.01f) {
                const FVector slid{
                    safe.X + slideDelta.X,
                    safe.Y + slideDelta.Y,
                    safe.Z + slideDelta.Z
                };
                const FVector slidEnd{ start.X + slid.X, start.Y + slid.Y, start.Z + slid.Z };
                FCheckResult hit2{};
                hit2.Time = 1.0f;
                const int32_t slidClear = g_fnSingleLineCheck(
                    xLevel, &hit2, pawn, &slidEnd, &start, kTraceFlagsAntiWallClip, extent);
                if (slidClear != 0 || hit2.Time >= 0.99f) {
                    return slid;
                }
                float t2 = hit2.Time - 0.03f;
                if (t2 < 0.0f) t2 = 0.0f;
                return FVector{ slid.X * t2, slid.Y * t2, slid.Z * t2 };
            }
        }
    }
    return safe;
}

static void __fastcall Hooked_PlayerTick(APlayerController* pc, void* /*edx*/, float deltaTime) {
    if (!IsValidPtr(pc)) {
        g_origPlayerTick(pc, deltaTime);
        return;
    }

    if (!g_configLoaded) {
        EnsureRuntimeConfigLoaded();
    }
    if (!g_off.valid) {
        EnsureOffsetsResolved(pc);
    }
    if (pc != g_localPC) {
        BindLocalPlayerController(pc);
    }

    // Live in-game toggle hotkey (default F9)
    if (g_cfg.toggleVk > 0) {
        const bool isDown = ((GetAsyncKeyState(g_cfg.toggleVk) & 0x8000) != 0) && IsCurrentProcessForeground();
        if (isDown && !g_toggleKeyWasDown) {
            g_enabled = !g_enabled;
            if (!g_enabled) {
                ResetAllSmoothOffsets();
                g_hasPreAdjust = false;
                ResetVerticalSmoothState();
            }
            DebugLog("Live toggle via VK=0x%02X -> %s (eff=%.0fms ping=%.0fms smoothed=%llu snaps=%llu wallClips=%llu crouchSnaps=%llu)",
                     g_cfg.toggleVk, g_enabled ? "ON" : "OFF",
                     g_activeSmoothTimeMs, g_hasFilteredPing ? g_filteredPingMs : 0.0f,
                     (unsigned long long)g_smoothCount,
                     (unsigned long long)g_snapResetCount,
                     (unsigned long long)g_wallClipHits,
                     (unsigned long long)g_crouchSnapCount);
            FlushDebugLog();
            SendHudToggleMessage(pc, g_enabled);
        }
        g_toggleKeyWasDown = isDown;
    }

    // Live in-game INI hot-reload hotkey (default F10)
    if (g_cfg.reloadVk > 0) {
        const bool isDown = ((GetAsyncKeyState(g_cfg.reloadVk) & 0x8000) != 0) && IsCurrentProcessForeground();
        if (isDown && !g_reloadKeyWasDown) {
            g_cfg = LoadSmoothConfig(true);
            g_enabled = g_cfg.enabled;
            if (g_cfg.autoSmooth && g_hasFilteredPing) {
                float adapted = 55.0f + 0.45f * g_filteredPingMs;
                if (adapted < g_cfg.autoMinMs) adapted = g_cfg.autoMinMs;
                if (adapted > g_cfg.autoMaxMs) adapted = g_cfg.autoMaxMs;
                g_activeSmoothTimeMs = adapted;
            } else {
                g_activeSmoothTimeMs = g_cfg.smoothTimeMs;
            }
            if (!g_enabled) {
                ResetAllSmoothOffsets();
                g_hasPreAdjust = false;
                ResetVerticalSmoothState();
            }
            DebugLog("Hot-reloaded INI via VK=0x%02X: Enabled=%d AutoSmooth=%d[%.0f..%.0fms] SmoothTimeMs=%.1f Active=%.1fms Ping=%.1fms",
                     g_cfg.reloadVk, g_enabled ? 1 : 0, g_cfg.autoSmooth ? 1 : 0,
                     g_cfg.autoMinMs, g_cfg.autoMaxMs, g_cfg.smoothTimeMs,
                     g_activeSmoothTimeMs, g_hasFilteredPing ? g_filteredPingMs : 0.0f);
            FlushDebugLog();
            SendHudReloadMessage(pc);
        }
        g_reloadKeyWasDown = isDown;
    }

    if (g_off.valid) {
        // Reset per-frame render sync & PlayerCalcView cache flags at the start of each tick
        g_hasFrameCamOffset = false;
        g_frameCachedRawLoc = {0.0f, 0.0f, 0.0f};
        g_pendMaskCached = false;
        g_pendMaskCachedRawLoc = {0.0f, 0.0f, 0.0f};
        g_pendMaskAppliedOffset = {0.0f, 0.0f, 0.0f};
        g_frameTraceLoggedThisTick = false;
        g_handsBaseFrameValid = false;
        g_frameAppliedOffset = {0.0f, 0.0f, 0.0f};
        g_handsAppliedOffset = {0.0f, 0.0f, 0.0f};
        g_frameZGuardChecked = false;
        g_hadAdjustThisTick = false;
        g_adjustRawDeltaZ = 0.0f;
        g_tickAbsorbedDeltaX = 0.0f;
        g_tickAbsorbedDeltaY = 0.0f;
        g_hadSnapResetThisTick = false;

        // Alt+Tab / loading hitch / extreme stall guard (> 250ms single frame):
        // Flush stale offsets & vertical spring state so returning from Alt+Tab never triggers a phantom snap,
        // while tolerating 5-10 FPS gameplay hitches without hard-snapping active smoothing!
        if (deltaTime > 0.25f) {
            ResetAllSmoothOffsets();
            ResetVerticalSmoothState();
            g_hasPreAdjust = false;
        }
        g_lastFrameDt = (deltaTime > 0.0005f && deltaTime <= 0.25f) ? deltaTime : 0.016f;

        g_xyPrevImpAge += g_lastFrameDt;
        g_xyFlipAge += g_lastFrameDt;
        if (g_xyFlipAge > 0.25f) {
            g_xyFlipCount = 0;
        }
        if (g_xyTurbTimer > 0.0f) {
            g_xyTurbTimer -= g_lastFrameDt;
            if (g_xyTurbTimer < 0.0f) g_xyTurbTimer = 0.0f;
        }

        AActor* pawn = static_cast<AActor*>(ReadPtr(pc, g_off.pcPawn));
        if (IsValidPtr(pawn) && !g_off.pawnOffsetsAttempted) {
            EnsurePawnOffsetsResolved(pawn);
        }
        const bool isMpClient = IsMultiplayerClientPawn(pawn);

        // Update slow-filtered live ExactPing (seconds -> ms) & adaptive horizontal smoothing target
        if (isMpClient && g_off.pcExactPing >= 0) {
            const float exactPingSec = ReadFloat(pc, g_off.pcExactPing);
            if (exactPingSec > 0.001f && exactPingSec < 2.0f) {
                const float rawPingMs = exactPingSec * 1000.0f;
                if (!g_hasFilteredPing) {
                    g_filteredPingMs = rawPingMs;
                    g_hasFilteredPing = true;
                } else {
                    const float alpha = 1.0f - std::exp(-g_lastFrameDt / 1.5f);
                    g_filteredPingMs += (rawPingMs - g_filteredPingMs) * alpha;
                }
            }
        }
        if (g_cfg.autoSmooth && g_hasFilteredPing) {
            float adapted = 55.0f + 0.45f * g_filteredPingMs;
            if (adapted < g_cfg.autoMinMs) adapted = g_cfg.autoMinMs;
            if (adapted > g_cfg.autoMaxMs) adapted = g_cfg.autoMaxMs;
            g_activeSmoothTimeMs = adapted;
        } else {
            g_activeSmoothTimeMs = g_cfg.smoothTimeMs;
        }

        if (!IsValidPtr(pawn) || !isMpClient || pawn != g_lastPawn) {
            // Singleplayer/Host (ROLE_Authority), dead, respawned, spectator, or pawn change:
            // Stay 100% dormant and never carry stale offsets across pawns!
            ResetAllSmoothOffsets();
            g_hasPreAdjust = false;
            g_preAdjustPawn = nullptr;
            g_lastPawn = pawn;
            g_localHands = nullptr;
            g_localActiveItem = nullptr;
            g_localActiveItemHasScopePortal = false;
            ResetVerticalSmoothState();
        } else if (g_enabled && g_hasPreAdjust && g_preAdjustPawn == pawn && g_fnClientUpdatePos) {
            const bool needReplay = ReadBoolProp(pc, g_off.pcUpdatePosOff, g_off.pcUpdatePosMask);
            if (needReplay) {
                // Execute SWAT4's own ClientUpdatePosition() BEFORE PlayerMove(deltaTime) so we capture
                // the 100% pure horizontal (X, Y) prediction-error delta without normal walking bias!
                // Vertical (Z) smoothing is intentionally deferred until Hooked_PlayerCalcView (AFTER
                // PlayerMove + Crouch/UnCrouch + Pawn.UpdateEyeHeight complete) so we never double-compensate
                // UE2's own OldZ eye-height smoother during rapid crouching!
                g_origProcessEvent(reinterpret_cast<UObject*>(pc), g_fnClientUpdatePos, nullptr, nullptr);

                AActor* pawnAfter = static_cast<AActor*>(ReadPtr(pc, g_off.pcPawn));
                if (pawnAfter == pawn) {
                    const FVector newLoc = ReadPawnEyePos(pawn);
                    const float deltaX = g_preAdjustLoc.X - newLoc.X;
                    const float deltaY = g_preAdjustLoc.Y - newLoc.Y;
                    const float rawDeltaZ = g_cfg.smoothVertical ? (g_preAdjustLoc.Z - newLoc.Z) : 0.0f;
                    const float dist2DSq = deltaX * deltaX + deltaY * deltaY;
                    const float dist3DSq = dist2DSq + rawDeltaZ * rawDeltaZ;
                    const float maxSq = g_cfg.maxSmoothDist * g_cfg.maxSmoothDist;
                    const float minSq = g_cfg.minSmoothDist * g_cfg.minSmoothDist;

                    if (dist3DSq >= maxSq) {
                        // Teleport / round reset / huge desync: snap immediately
                        ResetAllSmoothOffsets();
                        ResetVerticalSmoothState();
                        g_hadSnapResetThisTick = true;
                        ++g_snapResetCount;
                        if (g_cfg.verboseLog) {
                            DebugLog("Snap reset (large delta=%.1f uu > max=%.1f)", std::sqrt(dist3DSq), g_cfg.maxSmoothDist);
                        }
                    } else {
                        g_hadAdjustThisTick = true;
                        g_adjustRawDeltaZ = rawDeltaZ;

                        if (dist2DSq >= minSq) {
                            g_tickAbsorbedDeltaX = deltaX;
                            g_tickAbsorbedDeltaY = deltaY;
                            RecordXyImpulseAndUpdateTurbulence(deltaX, deltaY);
                            ApplyXyImpulseToSpring(deltaX, deltaY, ComputeEffectiveHorizontalOmega());

                            const float dist = std::sqrt(dist2DSq);
                            ++g_smoothCount;
                            g_sumDeltaDist += dist;
                            if (dist > g_maxDeltaDist) g_maxDeltaDist = dist;

                            if (g_cfg.verboseLog) {
                                DebugLog("Smoothed correction #%llu: dXY=(%.2f,%.2f) rawDZ=%.2f dist2D=%.2f uu (~%.1f cm) totalOff=%.2f uu%s",
                                         (unsigned long long)g_smoothCount,
                                         deltaX, deltaY, rawDeltaZ, dist, dist * 2.0f,
                                         std::sqrt(VecLenSq(g_smoothOffset)),
                                         g_xyC1Active ? " [XY-C1]" : "");
                            }
                        }
                    }
                } else {
                    ResetAllSmoothOffsets();
                    ResetVerticalSmoothState();
                    g_hadSnapResetThisTick = true;
                    g_lastPawn = pawnAfter;
                }
            }
        }
        g_hasPreAdjust = false;

        // Smooth decay toward zero once per PlayerTick:
        // - Horizontal (X, Y): single-stage analytic critically damped spring (omega = 2.4 / SmoothTimeMs)
        //   with strict non-overshoot velocity clamp on normal corrections, smoothly shifting into a C^1
        //   velocity-continuous low-pass spring (omega -> 9 rad/s) during high-frequency opposing flip
        //   turbulence (e.g. WASD + rapid crouching) to eliminate 200+ uu/s velocity-slam camera tremor!
        // - Vertical (Z): 100ms exponential matching SWAT4's Pawn.UpdateEyeHeight (smooth = 10 * dt),
        //   preventing secondary overshoot even if horizontal SmoothTimeMs is raised to 200..300ms!
        if (g_enabled) {
            float dt = deltaTime;
            if (dt < 0.0f) dt = 0.0f;
            if (dt > 0.15f) dt = 0.15f;

            // Smoothly blend XY stiffness between normal omega and calm turbulence omega (zero stiffness jump!)
            const float targetXyBlend = (g_xyTurbTimer > 0.0f) ? 1.0f : 0.0f;
            const float xyBlendRate = (targetXyBlend > g_xyTurbBlend) ? 12.0f : 4.0f;
            float xyBlendStep = xyBlendRate * dt;
            if (xyBlendStep > 1.0f) xyBlendStep = 1.0f;
            g_xyTurbBlend += (targetXyBlend - g_xyTurbBlend) * xyBlendStep;

            const float omegaXY = ComputeEffectiveHorizontalOmega();

            // Clean zero-jerk exit from C^1 turbulence mode once flips subside and velocities are inside envelope
            if (g_xyC1Active && g_xyTurbTimer <= 0.0f) {
                const bool okX = (std::fabs(g_smoothOffset.X) < 0.25f && std::fabs(g_smoothVelX) < 5.0f) ||
                                 (g_smoothOffset.X > 0.0f && g_smoothVelX <= 0.0f && g_smoothVelX >= -omegaXY * g_smoothOffset.X) ||
                                 (g_smoothOffset.X < 0.0f && g_smoothVelX >= 0.0f && g_smoothVelX <= -omegaXY * g_smoothOffset.X);
                const bool okY = (std::fabs(g_smoothOffset.Y) < 0.25f && std::fabs(g_smoothVelY) < 5.0f) ||
                                 (g_smoothOffset.Y > 0.0f && g_smoothVelY <= 0.0f && g_smoothVelY >= -omegaXY * g_smoothOffset.Y) ||
                                 (g_smoothOffset.Y < 0.0f && g_smoothVelY >= 0.0f && g_smoothVelY <= -omegaXY * g_smoothOffset.Y);
                if (okX && okY) {
                    g_xyC1Active = false;
                }
            }

            const float expXY = std::exp(-omegaXY * dt);

            if (std::fabs(g_smoothOffset.X) > 0.02f || std::fabs(g_smoothVelX) > 0.5f) {
                if (!g_xyC1Active) {
                    ClampSpringVelNonOvershoot(g_smoothOffset.X, g_smoothVelX, omegaXY);
                }
                const float cX = g_smoothVelX + omegaXY * g_smoothOffset.X;
                g_smoothOffset.X = (g_smoothOffset.X + cX * dt) * expXY;
                g_smoothVelX = (g_smoothVelX - omegaXY * cX * dt) * expXY;
                if (std::fabs(g_smoothOffset.X) < 0.02f && std::fabs(g_smoothVelX) < 0.5f) {
                    g_smoothOffset.X = 0.0f;
                    g_smoothVelX = 0.0f;
                }
            } else {
                g_smoothOffset.X = 0.0f;
                g_smoothVelX = 0.0f;
            }

            if (std::fabs(g_smoothOffset.Y) > 0.02f || std::fabs(g_smoothVelY) > 0.5f) {
                if (!g_xyC1Active) {
                    ClampSpringVelNonOvershoot(g_smoothOffset.Y, g_smoothVelY, omegaXY);
                }
                const float cY = g_smoothVelY + omegaXY * g_smoothOffset.Y;
                g_smoothOffset.Y = (g_smoothOffset.Y + cY * dt) * expXY;
                g_smoothVelY = (g_smoothVelY - omegaXY * cY * dt) * expXY;
                if (std::fabs(g_smoothOffset.Y) < 0.02f && std::fabs(g_smoothVelY) < 0.5f) {
                    g_smoothOffset.Y = 0.0f;
                    g_smoothVelY = 0.0f;
                }
            } else {
                g_smoothOffset.Y = 0.0f;
                g_smoothVelY = 0.0f;
            }

            if (std::fabs(g_smoothOffset.Z) > 0.02f) {
                constexpr float kTauZSec = 0.100f;
                g_smoothOffset.Z *= std::exp(-dt / kTauZSec);
                if (std::fabs(g_smoothOffset.Z) < 0.02f) {
                    g_smoothOffset.Z = 0.0f;
                }
            } else {
                g_smoothOffset.Z = 0.0f;
            }
        } else {
            ResetAllSmoothOffsets();
        }

        // Refresh live first-person Hands & ActiveItem pointers every tick (multiplayer clients only)
        if (IsValidPtr(g_lastPawn) && isMpClient && g_off.pawnHands >= 0) {
            g_localHands = static_cast<AActor*>(ReadPtr(g_lastPawn, g_off.pawnHands));
        } else {
            g_localHands = nullptr;
        }
        if (IsValidPtr(g_lastPawn) && isMpClient && g_off.pawnActiveItem >= 0) {
            UObject* activeItem = static_cast<UObject*>(ReadPtr(g_lastPawn, g_off.pawnActiveItem));
            g_localActiveItem = activeItem;
            const WeaponMetaEntry* meta = ResolveWeaponMeta(activeItem);
            g_localActiveItemHasScopePortal = (meta && meta->hasScopePortal);
        } else {
            g_localActiveItem = nullptr;
            g_localActiveItemHasScopePortal = false;
        }

        // Periodic lightweight stats summary (every 30s when new corrections happened)
        const uint64_t nowMs = GetTickCount64();
        if (g_cfg.debugLog &&
            (g_smoothCount > g_lastLoggedSmoothCount || g_crouchSnapCount > g_lastLoggedCrouchCount) &&
            (nowMs - g_lastSummaryMs) >= 30000) {
            g_lastSummaryMs = nowMs;
            g_lastLoggedSmoothCount = g_smoothCount;
            g_lastLoggedCrouchCount = g_crouchSnapCount;
            const double avgDist = (g_smoothCount > 0) ? (g_sumDeltaDist / static_cast<double>(g_smoothCount)) : 0.0;
            DebugLog("Stats: smoothed=%llu avg=%.2f uu (~%.1f cm) max=%.2f uu (~%.1f cm) eff=%.0fms ping=%.0fms snapResets=%llu wallClips=%llu xyTurb=%llu xyGuard=%llu pendMask=%llu crouchSnaps=%llu zSprings=%llu handsSync=%llu reticleSync=%llu scopePortalSync=%llu",
                     (unsigned long long)g_smoothCount, avgDist, avgDist * 2.0,
                     g_maxDeltaDist, g_maxDeltaDist * 2.0f,
                     g_activeSmoothTimeMs, g_hasFilteredPing ? g_filteredPingMs : 0.0f,
                     (unsigned long long)g_snapResetCount,
                     (unsigned long long)g_wallClipHits,
                     (unsigned long long)g_xyTurbActivations,
                     (unsigned long long)g_xyGuardSnaps,
                     (unsigned long long)g_pendingReplayMasks,
                     (unsigned long long)g_crouchSnapCount,
                     (unsigned long long)g_zSpringActivations,
                     (unsigned long long)g_handsSyncCount,
                     (unsigned long long)g_reticleSyncCount,
                     (unsigned long long)g_scopePortalSyncCount);
            FlushDebugLog();
        }
    }

    g_origPlayerTick(pc, deltaTime);
}

static void __fastcall Hooked_PlayerCalcView(
    APlayerController* pc, void* /*edx*/, AActor** viewActor, FVector* camLoc, FRotator* camRot)
{
    g_origPlayerCalcView(pc, viewActor, camLoc, camRot);

    if (!g_enabled || !g_off.valid || pc != g_localPC || !viewActor || !camLoc) {
        return;
    }

    AActor* pawn = static_cast<AActor*>(ReadPtr(pc, g_off.pcPawn));
    const bool isBehind = (g_off.pcBehindViewOff >= 0 && g_off.pcBehindViewMask != 0 &&
                           ReadBoolProp(pc, g_off.pcBehindViewOff, g_off.pcBehindViewMask));
    if (!IsValidPtr(pawn) || !IsMultiplayerClientPawn(pawn) || isBehind) {
        g_hasFrameCamOffset = false;
        g_pendMaskCached = false;
        ResetVerticalSmoothState();
        if (g_handsBaseFrameValid && IsValidPtr(g_localHands)) {
            SyncHandsToOffset(g_localHands, {0.0f, 0.0f, 0.0f});
        }
        return;
    }
    if (*viewActor != pawn) {
        // Optiwand / helmet-cam / sniper PIP / spectator sub-viewport: leave camera untouched
        // without clobbering the main first-person viewport's Hands sync!
        return;
    }

    const float rawCamX = camLoc->X;
    const float rawCamY = camLoc->Y;
    const float rawCamZ = camLoc->Z;

    // Check if ClientAdjustPosition already moved Pawn->Location to un-replayed ServerLoc and
    // PlayerCalcView was invoked BEFORE the next PlayerTick runs ClientUpdatePosition().
    // Mask that temporary ServerLoc shift for THIS frame only (never mutating g_smoothOffset or
    // polluting prevRawCam!) to prevent both 1-frame ServerLoc flashes AND xyGuard double-counting!
    const bool pendingReplay = (g_hasPreAdjust && g_preAdjustPawn == pawn &&
                                ReadBoolProp(pc, g_off.pcUpdatePosOff, g_off.pcUpdatePosMask));

    // Per-frame cache fast path: SWAT 4 calls eventPlayerCalcView 2-11 times on the exact same tick
    // (rendering, audio listener, HUD, crosshair). Reusing this tick's static wall-clipped offset
    // whenever rawCam is unchanged eliminates 90%+ redundant SingleLineCheck raycasts and Hands syncs!
    if (pendingReplay) {
        if (g_pendMaskCached) {
            const FVector dRaw{
                rawCamX - g_pendMaskCachedRawLoc.X,
                rawCamY - g_pendMaskCachedRawLoc.Y,
                rawCamZ - g_pendMaskCachedRawLoc.Z
            };
            if (VecLenSq(dRaw) <= 0.0025f) {
                camLoc->X += g_pendMaskAppliedOffset.X;
                camLoc->Y += g_pendMaskAppliedOffset.Y;
                camLoc->Z += g_pendMaskAppliedOffset.Z;
                if (g_handsBaseFrameValid && IsValidPtr(g_localHands)) {
                    SyncHandsToOffset(g_localHands, g_pendMaskAppliedOffset);
                }
                SyncFrteSceneReticle(pc, pawn, *camLoc, camRot);
                return;
            }
        }
    } else if (g_hasFrameCamOffset) {
        const FVector dRaw{
            rawCamX - g_frameCachedRawLoc.X,
            rawCamY - g_frameCachedRawLoc.Y,
            rawCamZ - g_frameCachedRawLoc.Z
        };
        if (VecLenSq(dRaw) <= 0.0025f) {
            camLoc->X += g_frameAppliedOffset.X;
            camLoc->Y += g_frameAppliedOffset.Y;
            camLoc->Z += g_frameAppliedOffset.Z;
            if (g_handsBaseFrameValid && IsValidPtr(g_localHands)) {
                SyncHandsToOffset(g_localHands, g_frameAppliedOffset);
            }
            SyncFrteSceneReticle(pc, pawn, *camLoc, camRot);
            return;
        }
    }

    FVector tempMask{0.0f, 0.0f, 0.0f};
    if (pendingReplay) {
        const FVector curEye = ReadPawnEyePos(pawn);
        const FVector diff{
            g_preAdjustLoc.X - curEye.X,
            g_preAdjustLoc.Y - curEye.Y,
            g_cfg.smoothVertical ? (g_preAdjustLoc.Z - curEye.Z) : 0.0f
        };
        const float maxSq = g_cfg.maxSmoothDist * g_cfg.maxSmoothDist;
        const float diffSq = VecLenSq(diff);
        if (diffSq >= maxSq) {
            // Large teleport / round spawn pending replay: snap immediately with zero ghosting!
            g_pendMaskAppliedOffset = {0.0f, 0.0f, 0.0f};
            g_pendMaskCachedRawLoc = {rawCamX, rawCamY, rawCamZ};
            g_pendMaskCached = true;
            if (g_handsBaseFrameValid && IsValidPtr(g_localHands)) {
                SyncHandsToOffset(g_localHands, {0.0f, 0.0f, 0.0f});
            }
            SyncFrteSceneReticle(pc, pawn, *camLoc, camRot);
            return;
        }
        tempMask = diff;
        if (diffSq > 0.0001f) {
            ++g_pendingReplayMasks;
        }
    }

    // Unified post-UpdateEyeHeight 3D guard (runs strictly once per rendered frame on main 1st-person view):
    // 1) Post-tick raw horizontal (X, Y) safety net catches any uncaptured horizontal teleports occurring
    //    outside ClientUpdatePosition (e.g. UnCrouch FindSpot / net shifts) while staying 100% invisible
    //    to normal WASD, sharp A/D reversals, and leaning.
    // 2) Vertical Z guard tracks rawCamZ directly + engages an on-demand C^1 critically damped Z-spring
    //    during rapid-crouch turbulence, softening smoothly (24 -> 12 rad/s, soft vel damping) under
    //    continuous rapid-crouch bursts while keeping single quick crouch-taps crisp with zero dip!
    if (!g_frameZGuardChecked && !pendingReplay) {
        g_frameZGuardChecked = true;
        const float dt = g_lastFrameDt;
        const FVector pawnVel = (g_off.actorVel >= 0) ? ReadVec(pawn, g_off.actorVel) : FVector{0.0f, 0.0f, 0.0f};

        // --- Post-tick raw horizontal (X, Y) uncaptured-jump safety net ---
        if (g_hadSnapResetThisTick) {
            g_hasPrevRawCamXY = false;
        } else if (g_hasPrevRawCamXY && g_off.actorVel >= 0) {
            const float unexpX = (rawCamX - g_prevRawCamX) + g_tickAbsorbedDeltaX - pawnVel.X * dt;
            const float unexpY = (rawCamY - g_prevRawCamY) + g_tickAbsorbedDeltaY - pawnVel.Y * dt;
            const float unexpDistSq = unexpX * unexpX + unexpY * unexpY;
            const float maxSq = g_cfg.maxSmoothDist * g_cfg.maxSmoothDist;
            const float maxLegitXY = 450.0f * dt + 3.5f;
            if (unexpDistSq >= maxSq) {
                g_smoothOffset.X = 0.0f;
                g_smoothOffset.Y = 0.0f;
                g_smoothVelX = 0.0f;
                g_smoothVelY = 0.0f;
                ResetXyTurbulenceState();
                ++g_snapResetCount;
            } else if (unexpDistSq > maxLegitXY * maxLegitXY) {
                const float absorbX = -unexpX;
                const float absorbY = -unexpY;
                RecordXyImpulseAndUpdateTurbulence(absorbX, absorbY);
                ApplyXyImpulseToSpring(absorbX, absorbY, ComputeEffectiveHorizontalOmega());
                ++g_xyGuardSnaps;
                if (g_cfg.verboseLog) {
                    DebugLog("Smoothed uncaptured horizontal snap #%llu: dXY=(%.2f,%.2f) dist2D=%.2f uu (~%.1f cm) totalOff=%.2f uu",
                             (unsigned long long)g_xyGuardSnaps, absorbX, absorbY,
                             std::sqrt(unexpDistSq), std::sqrt(unexpDistSq) * 2.0f,
                             std::sqrt(VecLenSq(g_smoothOffset)));
                }
            }
        }
        g_prevRawCamX = rawCamX;
        g_prevRawCamY = rawCamY;
        g_hasPrevRawCamXY = true;

        // --- Vertical Z guard + rapid-crouch C^1 spring ---
        if (g_cfg.smoothVertical) {
            const float velZ = pawnVel.Z;
            const float expectedStepZ = velZ * dt;
            bool triggerTurb = false;
            bool bigTeleportZ = false;

            g_zSnapBurstAge += dt;
            if (g_zSnapBurstAge > 0.35f) {
                g_zSnapBurstCount = 0;
            }
            if (g_zHeavyTurbTimer > 0.0f) {
                g_zHeavyTurbTimer -= dt;
                if (g_zHeavyTurbTimer < 0.0f) g_zHeavyTurbTimer = 0.0f;
            }

            if (g_hasPrevRawCamZ) {
                const float residualJumpZ = (rawCamZ - g_prevRawCamZ) - expectedStepZ;
                const float absJumpZ = std::fabs(residualJumpZ);

                // Normal SWAT4 UpdateEyeHeight crouch moves at <= 320*dt (5.1uu@60fps, 3.2uu@100fps, 2.2uu@144fps);
                // lean vertical moves at <= 80*dt; stairs <= 160*dt.
                const float maxLegitStepZ = g_hadAdjustThisTick
                    ? (280.0f * dt + 1.2f)
                    : (330.0f * dt + 1.8f);

                if (absJumpZ >= g_cfg.maxSmoothDist) {
                    g_smoothOffset.Z = 0.0f;
                    ResetVerticalSmoothState();
                    bigTeleportZ = true;
                    ++g_snapResetCount;
                } else {
                    // Detect rapid sub-threshold +-1.5..maxLegitStepZ BaseEyeHeight sawtooth direction reversals:
                    // Require 2 consecutive sub-threshold reversals (e.g. down -> up -> down within 90ms)
                    // so a normal single quick crouch-tap NEVER falsely triggers the spring or heavy mode!
                    g_zReversalAge += dt;
                    if (g_zReversalAge > 0.09f) {
                        g_zReversalCount = 0;
                    }
                    if (absJumpZ <= maxLegitStepZ &&
                        g_prevResidualAge <= 0.06f && std::fabs(velZ) < 50.0f &&
                        residualJumpZ * g_prevResidualZ < 0.0f &&
                        absJumpZ >= 1.5f && std::fabs(g_prevResidualZ) >= 1.5f) {
                        ++g_zReversalCount;
                        g_zReversalAge = 0.0f;
                        if (g_zReversalCount >= 2) {
                            triggerTurb = true;
                            if (g_zHeavyTurbTimer <= 0.0f) {
                                TryStartFrameTrace();
                            }
                            g_zHeavyTurbTimer = 0.45f;
                        }
                    }
                    if (absJumpZ >= 1.2f && absJumpZ <= maxLegitStepZ) {
                        g_prevResidualZ = residualJumpZ;
                        g_prevResidualAge = 0.0f;
                    } else {
                        g_prevResidualAge += dt;
                    }

                    if (absJumpZ > maxLegitStepZ) {
                        ++g_zSnapBurstCount;
                        g_zSnapBurstAge = 0.0f;
                        // Single quick crouch-tap echo has <= 2 snaps with no XY flip turbulence -> keep
                        // crisp zero-dip velocity stop; continuous rapid crouching (3+ snaps, or 2+ snaps
                        // paired with active XY flip turbulence) enters calm heavy-turbulence damping!
                        if (g_zSnapBurstCount >= 3 || (g_zSnapBurstCount >= 2 && g_xyC1Active)) {
                            if (g_zHeavyTurbTimer <= 0.0f) {
                                TryStartFrameTrace();
                            }
                            g_zHeavyTurbTimer = 0.45f;
                        }
                        if (g_zSpringActive) {
                            const float curVisZ = g_zSpringPos + expectedStepZ;
                            g_smoothOffset.Z = curVisZ - rawCamZ;
                            if (g_zSpringVel * residualJumpZ < 0.0f) {
                                g_zSpringVel = (g_zHeavyTurbTimer > 0.0f) ? (g_zSpringVel * 0.65f) : 0.0f;
                            }
                        } else {
                            g_smoothOffset.Z -= residualJumpZ;
                        }
                        if (g_smoothOffset.Z > g_cfg.maxSmoothDist) g_smoothOffset.Z = g_cfg.maxSmoothDist;
                        if (g_smoothOffset.Z < -g_cfg.maxSmoothDist) g_smoothOffset.Z = -g_cfg.maxSmoothDist;
                        triggerTurb = true;
                        ++g_crouchSnapCount;
                        if (g_cfg.verboseLog) {
                            DebugLog("Smoothed vertical crouch/eye snap #%llu: residualZ=%.2f uu (~%.1f cm) adjustTick=%d smoothOffZ=%.2f uu%s",
                                     (unsigned long long)g_crouchSnapCount, residualJumpZ, residualJumpZ * 2.0f,
                                     g_hadAdjustThisTick ? 1 : 0, g_smoothOffset.Z,
                                     (g_zHeavyTurbTimer > 0.0f) ? " [Z-HEAVY]" : "");
                        }
                    } else if (g_hadAdjustThisTick && std::fabs(g_adjustRawDeltaZ) >= 1.5f &&
                               residualJumpZ * g_adjustRawDeltaZ < 0.0f) {
                        // Smaller stair/sill Z correction confirmed un-smoothed by UpdateEyeHeight
                        const float absAdjZ = std::fabs(g_adjustRawDeltaZ);
                        const float mag = (absJumpZ < absAdjZ) ? absJumpZ : absAdjZ;
                        if (mag >= 1.5f) {
                            if (g_zSpringActive) {
                                const float curVisZ = g_zSpringPos + expectedStepZ;
                                g_smoothOffset.Z = curVisZ - rawCamZ;
                                if (g_zSpringVel * residualJumpZ < 0.0f) {
                                    g_zSpringVel = (g_zHeavyTurbTimer > 0.0f) ? (g_zSpringVel * 0.65f) : 0.0f;
                                }
                            } else {
                                const float absorbZ = (g_adjustRawDeltaZ > 0.0f) ? mag : -mag;
                                g_smoothOffset.Z += absorbZ;
                            }
                            if (g_smoothOffset.Z > g_cfg.maxSmoothDist) g_smoothOffset.Z = g_cfg.maxSmoothDist;
                            if (g_smoothOffset.Z < -g_cfg.maxSmoothDist) g_smoothOffset.Z = -g_cfg.maxSmoothDist;
                            triggerTurb = true;
                        }
                    } else if (g_hadAdjustThisTick && std::fabs(g_adjustRawDeltaZ) >= 2.0f) {
                        triggerTurb = true;
                    }
                }
            }

            if (!bigTeleportZ) {
                if (triggerTurb) {
                    g_zTurbTimer = 0.30f; // 300ms velocity-continuous spring window
                } else if (g_zTurbTimer > 0.0f) {
                    g_zTurbTimer -= dt;
                    if (g_zTurbTimer < 0.0f) g_zTurbTimer = 0.0f;
                }

                const float targetZBlend = (g_zHeavyTurbTimer > 0.0f) ? 1.0f : 0.0f;
                const float zBlendRate = (targetZBlend > g_zHeavyBlend) ? 12.0f : 4.0f;
                float zBlendStep = zBlendRate * dt;
                if (zBlendStep > 1.0f) zBlendStep = 1.0f;
                g_zHeavyBlend += (targetZBlend - g_zHeavyBlend) * zBlendStep;

                const float targetZ = rawCamZ + g_smoothOffset.Z;

                if (g_zTurbTimer > 0.0f && !g_zSpringActive) {
                    g_zSpringActive = true;
                    g_zSpringPos = g_hasPrevUnclippedZ ? (g_prevUnclippedCamZ + expectedStepZ) : targetZ;
                    const float diff = g_zSpringPos - targetZ;
                    if (diff > g_cfg.maxSmoothDist) g_zSpringPos = targetZ + g_cfg.maxSmoothDist;
                    if (diff < -g_cfg.maxSmoothDist) g_zSpringPos = targetZ - g_cfg.maxSmoothDist;
                    g_zSpringVel = 0.0f;
                    ++g_zSpringActivations;
                } else if (g_zSpringActive) {
                    // Ride along with Physics Velocity.Z so falling/slopes incur zero spring lag
                    g_zSpringPos += expectedStepZ;
                }

                if (g_zSpringActive) {
                    // Exact analytic critically damped spring (w blends 24 -> 12 rad/s under heavy rapid crouch)
                    const float kSpringOmega = 24.0f + (12.0f - 24.0f) * g_zHeavyBlend;
                    const float e0 = g_zSpringPos - targetZ;
                    const float v0 = g_zSpringVel;
                    const float expTerm = std::exp(-kSpringOmega * dt);
                    const float c = v0 + kSpringOmega * e0;
                    const float e1 = (e0 + c * dt) * expTerm;
                    const float v1 = (v0 - kSpringOmega * c * dt) * expTerm;
                    g_zSpringPos = targetZ + e1;
                    g_zSpringVel = v1;

                    float totalOffZ = g_zSpringPos - rawCamZ;
                    if (totalOffZ > g_cfg.maxSmoothDist) {
                        totalOffZ = g_cfg.maxSmoothDist;
                        g_zSpringPos = rawCamZ + totalOffZ;
                    } else if (totalOffZ < -g_cfg.maxSmoothDist) {
                        totalOffZ = -g_cfg.maxSmoothDist;
                        g_zSpringPos = rawCamZ + totalOffZ;
                    }
                    g_lastSpringOffsetZ = totalOffZ;

                    if (g_zTurbTimer <= 0.0f && std::fabs(e1) <= 0.05f && std::fabs(v1) <= 1.0f) {
                        g_zSpringActive = false;
                        g_zSpringVel = 0.0f;
                        g_lastSpringOffsetZ = g_smoothOffset.Z;
                    }
                } else {
                    g_lastSpringOffsetZ = g_smoothOffset.Z;
                }

                g_prevUnclippedCamZ = g_zSpringActive ? g_zSpringPos : targetZ;
                g_hasPrevUnclippedZ = true;
            } else {
                g_prevUnclippedCamZ = rawCamZ;
                g_hasPrevUnclippedZ = true;
            }

            g_prevRawCamZ = rawCamZ;
            g_hasPrevRawCamZ = true;
        }
    }

    const float baseDesiredZ = (g_cfg.smoothVertical && g_zSpringActive) ? (g_zSpringPos - (rawCamZ + tempMask.Z)) : g_smoothOffset.Z;
    const FVector desiredOffset{
        g_smoothOffset.X + tempMask.X,
        g_smoothOffset.Y + tempMask.Y,
        baseDesiredZ + tempMask.Z
    };

    FVector applied{0.0f, 0.0f, 0.0f};
    if (VecLenSq(desiredOffset) > 0.0025f) {
        ULevel* xLevel = static_cast<ULevel*>(ReadPtr(pawn, g_off.actorXLevel));
        applied = ApplyAntiWallClip(xLevel, pawn, *camLoc, desiredOffset);
        camLoc->X += applied.X;
        camLoc->Y += applied.Y;
        camLoc->Z += applied.Z;
    }

    LogFrameTraceOnce(rawCamX, rawCamY, rawCamZ, *camLoc, camRot, applied, pendingReplay);

    if (pendingReplay) {
        g_pendMaskAppliedOffset = applied;
        g_pendMaskCachedRawLoc = {rawCamX, rawCamY, rawCamZ};
        g_pendMaskCached = true;
    } else {
        g_frameAppliedOffset = applied;
        g_frameCachedRawLoc = {rawCamX, rawCamY, rawCamZ};
        g_hasFrameCamOffset = true;
    }

    // Keep first-person Hands (+ bone-attached weapon) AND FRTE's separate 3D ADS reticle layer
    // (FRTEADSReticle) 100% lockstep with the final smoothed CameraLocation & CameraRotation!
    if (g_handsBaseFrameValid && IsValidPtr(g_localHands)) {
        SyncHandsToOffset(g_localHands, applied);
    }
    SyncFrteSceneReticle(pc, pawn, *camLoc, camRot);
}

// ============================================================================
// Public Hook Lifecycle
// ============================================================================
bool TryInstallSmoothHooks() {
    if (g_hooksInstalled.load(std::memory_order_acquire)) return true;
    WinLockGuard lk(g_hookInitLock);
    if (g_hooksInstalled.load(std::memory_order_acquire)) return true;

    // Loader-lock safe: ZERO file I/O or LoadLibrary here! Config & log load lazily on first PlayerTick.
    HMODULE hCore = GetModuleHandleW(L"Core.dll");
    HMODULE hEngine = GetModuleHandleW(L"Engine.dll");
    if (!hCore || !hEngine) {
        return false;
    }

    g_fnGetName = reinterpret_cast<FnGetName>(GetProcAddress(hCore, "?GetName@UObject@@QBEPBGXZ"));
    g_fnGetClass = reinterpret_cast<FnGetClass>(GetProcAddress(hCore, "?GetClass@UObject@@QBEPAVUClass@@XZ"));
    g_fnIsA = reinterpret_cast<FnIsA>(GetProcAddress(hCore, "?IsA@UObject@@QBEHPAVUClass@@@Z"));
    g_fnFindFunction = reinterpret_cast<FnFindFunction>(GetProcAddress(hCore, "?FindFunction@UObject@@QAEPAVUFunction@@VFName@@H@Z"));
    g_fnFNameCtor = reinterpret_cast<FnFNameCtor>(GetProcAddress(hCore, "??0FName@@QAE@PBGW4EFindName@@@Z"));
    g_fnFStringCtorW = reinterpret_cast<FnFStringCtorW>(GetProcAddress(hCore, "??0FString@@QAE@PBG@Z"));
    g_fnFStringDtor = reinterpret_cast<FnFStringDtor>(GetProcAddress(hCore, "??1FString@@QAE@XZ"));
    g_fnUPropertyStaticClass = reinterpret_cast<FnStaticClass>(GetProcAddress(hCore, "?StaticClass@UProperty@@SAPAVUClass@@XZ"));
    g_fnUBoolPropertyStaticClass = reinterpret_cast<FnStaticClass>(GetProcAddress(hCore, "?StaticClass@UBoolProperty@@SAPAVUClass@@XZ"));

    void* procPE = reinterpret_cast<void*>(GetProcAddress(hCore, "?ProcessEvent@UObject@@UAEXPAVUFunction@@PAX1@Z"));
    void* procPT = reinterpret_cast<void*>(GetProcAddress(hEngine, "?eventPlayerTick@APlayerController@@QAEXM@Z"));
    void* procPCV = reinterpret_cast<void*>(GetProcAddress(hEngine, "?eventPlayerCalcView@APlayerController@@QAEXAAPAVAActor@@AAVFVector@@AAVFRotator@@@Z"));
    g_fnSingleLineCheck = reinterpret_cast<FnSingleLineCheck>(
        GetProcAddress(hEngine, "?SingleLineCheck@ULevel@@UAEHAAUFCheckResult@@PAVAActor@@ABVFVector@@2KV4@@Z"));
    g_fnFarMoveActor = reinterpret_cast<FnFarMoveActor>(
        GetProcAddress(hEngine, "?FarMoveActor@ULevel@@UAEHPAVAActor@@VFVector@@HHH@Z"));
    g_fnRotatorGetAxes = reinterpret_cast<FnRotatorGetAxes>(
        GetProcAddress(hCore, "?GetAxes@FRotator@@QBEXAAVFVector@@00@Z"));
    void* procSP = reinterpret_cast<void*>(GetProcAddress(
        hEngine, "??0FScriptedPortalSceneNode@@QAE@PAVUViewport@@PAVFRenderTarget@@PAVAActor@@VFVector@@VFRotator@@M@Z"));

    if (!g_fnGetName || !g_fnGetClass || !g_fnIsA || !g_fnFindFunction || !g_fnFNameCtor ||
        !g_fnUPropertyStaticClass || !procPE || !procPT || !procPCV) {
        return false;
    }

    uint8_t* realPE = ResolveLocalJumpThunk(hCore, procPE);
    uint8_t* realPT = ResolveLocalJumpThunk(hEngine, procPT);
    uint8_t* realPCV = ResolveLocalJumpThunk(hEngine, procPCV);

    // Validate verified x86 prologues OR chain cleanly onto an existing 5-byte 0xE9 detour
    // installed by another plugin (e.g. msimg32.dll Swat4ReplayRec, winmm.dll Swat4MapScan):
    // ProcessEvent:       55 8B EC 6A FF          (push ebp; mov ebp,esp; push -1 — 5 bytes) or 0xE9 chain
    // eventPlayerTick:    51 56 57 51 8B F1       (push ecx; push esi; push edi; push ecx; mov esi,ecx — 6 bytes) or 0xE9 chain
    // eventPlayerCalcView:83 EC 1C 53 55 56       (sub esp,0x1C; push ebx; push ebp; push esi — 6 bytes) or 0xE9 chain
    size_t peLen = 0;
    const bool peChained = (realPE[0] == 0xE9);
    if (peChained) {
        peLen = 5;
    } else if (realPE[0] == 0x55 && realPE[1] == 0x8B && realPE[2] == 0xEC && realPE[3] == 0x6A) {
        peLen = 5;
    } else if (realPE[0] == 0x55 && realPE[1] == 0x8B && realPE[2] == 0xEC && realPE[3] == 0x83 && realPE[4] == 0xEC) {
        peLen = 6;
    }

    size_t ptLen = 0;
    const bool ptChained = (realPT[0] == 0xE9);
    if (ptChained) {
        ptLen = 5;
    } else if (realPT[0] == 0x51 && realPT[1] == 0x56 && realPT[2] == 0x57 && realPT[3] == 0x51 && realPT[4] == 0x8B && realPT[5] == 0xF1) {
        ptLen = 6;
    } else if (realPT[0] == 0x55 && realPT[1] == 0x8B && realPT[2] == 0xEC && realPT[3] == 0x6A) {
        ptLen = 5;
    }

    size_t pcvLen = 0;
    const bool pcvChained = (realPCV[0] == 0xE9);
    if (pcvChained) {
        pcvLen = 5;
    } else if (realPCV[0] == 0x83 && realPCV[1] == 0xEC && realPCV[3] == 0x53 && realPCV[4] == 0x55 && realPCV[5] == 0x56) {
        pcvLen = 6;
    } else if (realPCV[0] == 0x55 && realPCV[1] == 0x8B && realPCV[2] == 0xEC && realPCV[3] == 0x6A) {
        pcvLen = 5;
    }

    if (peLen == 0 || ptLen == 0 || pcvLen == 0) {
        return false;
    }

    const bool okPE = peChained
        ? InstallChainedJmpDetour(g_patchProcessEvent, realPE, reinterpret_cast<void*>(&Hooked_ProcessEvent), g_origProcessEvent)
        : InstallDetour(g_patchProcessEvent, realPE, peLen, reinterpret_cast<void*>(&Hooked_ProcessEvent), g_origProcessEvent);
    if (!okPE) {
        return false;
    }

    const bool okPT = ptChained
        ? InstallChainedJmpDetour(g_patchPlayerTick, realPT, reinterpret_cast<void*>(&Hooked_PlayerTick), g_origPlayerTick)
        : InstallDetour(g_patchPlayerTick, realPT, ptLen, reinterpret_cast<void*>(&Hooked_PlayerTick), g_origPlayerTick);
    if (!okPT) {
        RemoveDetour(g_patchProcessEvent);
        g_origProcessEvent = nullptr;
        return false;
    }

    const bool okPCV = pcvChained
        ? InstallChainedJmpDetour(g_patchPlayerCalcView, realPCV, reinterpret_cast<void*>(&Hooked_PlayerCalcView), g_origPlayerCalcView)
        : InstallDetour(g_patchPlayerCalcView, realPCV, pcvLen, reinterpret_cast<void*>(&Hooked_PlayerCalcView), g_origPlayerCalcView);
    if (!okPCV) {
        RemoveDetour(g_patchPlayerTick);
        RemoveDetour(g_patchProcessEvent);
        g_origPlayerTick = nullptr;
        g_origProcessEvent = nullptr;
        return false;
    }

    g_installedPE = realPE;
    g_installedPT = realPT;
    g_installedPCV = realPCV;
    g_installedPELen = peLen;
    g_installedPTLen = ptLen;
    g_installedPCVLen = pcvLen;
    g_installedPEChained = peChained;
    g_installedPTChained = ptChained;
    g_installedPCVChained = pcvChained;

    // Optional hook for weapon PIP scope portals (ScopeBase / SwatWeaponFR RenderTexture -> DrawPortal):
    // Verified identical 8-byte prologue in SWAT4 1.1 & SWAT4X:
    //   8B 44 24 28  (mov eax, [esp+0x28])
    //   8B 54 24 1C  (mov edx, [esp+0x1C])
    if (procSP) {
        uint8_t* realSP = ResolveLocalJumpThunk(hEngine, procSP);
        if (realSP) {
            if (realSP[0] == 0xE9) {
                if (InstallChainedJmpDetour(g_patchScriptedPortal, realSP,
                                            reinterpret_cast<void*>(&Hooked_FScriptedPortalSceneNodeCtor),
                                            g_origScriptedPortalCtor)) {
                    g_installedSP = realSP;
                    g_installedSPLen = 5;
                    g_installedSPChained = true;
                }
            } else if (realSP[0] == 0x8B && realSP[1] == 0x44 && realSP[2] == 0x24 && realSP[3] == 0x28 &&
                       realSP[4] == 0x8B && realSP[5] == 0x54 && realSP[6] == 0x24 && realSP[7] == 0x1C) {
                if (InstallDetour(g_patchScriptedPortal, realSP, 8,
                                  reinterpret_cast<void*>(&Hooked_FScriptedPortalSceneNodeCtor),
                                  g_origScriptedPortalCtor)) {
                    g_installedSP = realSP;
                    g_installedSPLen = 8;
                    g_installedSPChained = false;
                }
            }
        }
    }

    g_hooksInstalled.store(true, std::memory_order_release);
    return true;
}

void UninstallSmoothHooks() {
    WinLockGuard lk(g_hookInitLock);
    if (!g_hooksInstalled.exchange(false)) return;
    if (g_smoothCount > 0 || g_snapResetCount > 0 || g_crouchSnapCount > 0) {
        const double avgDist = (g_smoothCount > 0) ? (g_sumDeltaDist / static_cast<double>(g_smoothCount)) : 0.0;
        DebugLog("Final stats: smoothed=%llu avg=%.2f uu (~%.1f cm) max=%.2f uu (~%.1f cm) eff=%.0fms ping=%.0fms snapResets=%llu wallClips=%llu xyTurb=%llu xyGuard=%llu pendMask=%llu crouchSnaps=%llu zSprings=%llu handsSync=%llu reticleSync=%llu scopePortalSync=%llu",
                 (unsigned long long)g_smoothCount, avgDist, avgDist * 2.0,
                 g_maxDeltaDist, g_maxDeltaDist * 2.0f,
                 g_activeSmoothTimeMs, g_hasFilteredPing ? g_filteredPingMs : 0.0f,
                 (unsigned long long)g_snapResetCount,
                 (unsigned long long)g_wallClipHits,
                 (unsigned long long)g_xyTurbActivations,
                 (unsigned long long)g_xyGuardSnaps,
                 (unsigned long long)g_pendingReplayMasks,
                 (unsigned long long)g_crouchSnapCount,
                 (unsigned long long)g_zSpringActivations,
                 (unsigned long long)g_handsSyncCount,
                 (unsigned long long)g_reticleSyncCount,
                 (unsigned long long)g_scopePortalSyncCount);
    }
    CloseDebugLog();
    RemoveDetour(g_patchScriptedPortal);
    RemoveDetour(g_patchPlayerCalcView);
    RemoveDetour(g_patchPlayerTick);
    RemoveDetour(g_patchProcessEvent);
    g_origScriptedPortalCtor = nullptr;
    g_origPlayerCalcView = nullptr;
    g_origPlayerTick = nullptr;
    g_origProcessEvent = nullptr;
    g_localPC = nullptr;
    g_lastPawn = nullptr;
    g_localHands = nullptr;
    g_localActiveItem = nullptr;
    g_localActiveItemHasScopePortal = false;
    g_inWeaponScopePortal = false;
    g_retOff = {};
    g_weaponMetaCount = 0;
    ResetAllSmoothOffsets();
    ResetVerticalSmoothState();
}

bool AreSmoothHooksActive() {
    return g_hooksInstalled.load(std::memory_order_acquire);
}

} // namespace swat4smooth
