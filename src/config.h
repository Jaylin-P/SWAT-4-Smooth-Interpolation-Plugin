#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

namespace swat4smooth {

extern HMODULE g_selfModule;

struct SmoothConfig {
    bool enabled = true;            // Master enable (can also toggle live with ToggleKey)
    bool autoSmooth = true;         // Auto-adapt horizontal SmoothTimeMs from live PlayerController.ExactPing
    float autoMinMs = 100.0f;       // Lower bound (ms) for AutoSmooth (smooth low-ping baseline)
    float autoMaxMs = 200.0f;       // Upper bound (ms) for AutoSmooth (extended cross-region high-ping buffer)
    float smoothTimeMs = 100.0f;    // Fixed horizontal time constant (ms) when AutoSmooth=0 (also initial fallback)
    float maxSmoothDist = 128.0f;   // Max smoothable correction distance in Unreal Units (~2.5m); larger snaps instantly
    float minSmoothDist = 0.25f;    // Ignore sub-0.25 uu noise (~0.5 cm)
    bool antiWallClip = true;       // SingleLineCheck against static world geometry (0x0084) with wall-plane slide
    float wallClipExtent = 0.0f;    // Ray extent (uu); 0.0 avoids false doorframe/wall-skin grazing hits
    bool smoothVertical = true;     // Also smooth Z-axis (stairs/crouch snaps); set 0 for horizontal-only
    int toggleVk = VK_F9;           // Live in-game toggle hotkey (default F9; 0 = disabled)
    int reloadVk = VK_F10;          // Live in-game INI hot-reload hotkey (default F10; 0 = disabled)
    bool showToggleHint = true;     // Print in-game HUD ChatPanel hint when toggling/reloading
    bool debugLog = false;          // Write Swat4Smooth.log next to ddraw.dll (0=silent zero disk I/O)
    bool verboseLog = false;        // Log every individual correction event (can grow large)
};

std::wstring GetDllDirectory();
SmoothConfig LoadSmoothConfig(bool isReload = false);
void InitDebugLog(bool enabled);
void DebugLog(const char* fmt, ...);
void FlushDebugLog();
void CloseDebugLog();

} // namespace swat4smooth
