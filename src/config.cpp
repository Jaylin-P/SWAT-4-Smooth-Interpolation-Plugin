#include "config.h"
#include "win_lock.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace swat4smooth {

static WinLock g_logLock;
static bool g_logEnabled = false;
static std::wstring g_logPath;
static FILE* g_logFile = nullptr;

std::wstring GetDllDirectory() {
    wchar_t buf[MAX_PATH] = {};
    if (g_selfModule) {
        DWORD n = GetModuleFileNameW(g_selfModule, buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::wstring s(buf, n);
            size_t pos = s.find_last_of(L"\\/");
            if (pos != std::wstring::npos) {
                return s.substr(0, pos);
            }
        }
    }
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring s(buf, n);
        size_t pos = s.find_last_of(L"\\/");
        if (pos != std::wstring::npos) {
            return s.substr(0, pos);
        }
    }
    return L".";
}

static int ParseHotkey(const wchar_t* s, int defVk) {
    if (!s || !s[0]) return defVk;
    // Allow F1..F12
    if ((s[0] == L'F' || s[0] == L'f') && s[1] >= L'1' && s[1] <= L'9') {
        int fnum = _wtoi(s + 1);
        if (fnum >= 1 && fnum <= 12) return VK_F1 + (fnum - 1);
    }
    // Allow "0" or "None" to disable hotkey
    if (s[0] == L'0' && s[1] == L'\0') return 0;
    if (_wcsicmp(s, L"none") == 0 || _wcsicmp(s, L"off") == 0) return 0;
    // Allow decimal or hex VK code (e.g. 0x78)
    wchar_t* endp = nullptr;
    long v = wcstol(s, &endp, 0);
    if (endp && endp != s && v >= 0 && v <= 255) {
        return static_cast<int>(v);
    }
    return defVk;
}

static float ReadIniFloat(const wchar_t* section, const wchar_t* key, float defVal, const wchar_t* path) {
    wchar_t buf[64] = {};
    DWORD n = GetPrivateProfileStringW(section, key, L"", buf, 64, path);
    if (n == 0) return defVal;
    wchar_t* endp = nullptr;
    float v = static_cast<float>(wcstod(buf, &endp));
    if (!endp || endp == buf) return defVal;
    return v;
}

SmoothConfig LoadSmoothConfig(bool isReload) {
    SmoothConfig cfg{};
    std::wstring iniPath = GetDllDirectory() + L"\\Swat4Smooth.ini";

    cfg.enabled = GetPrivateProfileIntW(L"Smooth", L"Enabled", 1, iniPath.c_str()) != 0;
    cfg.autoSmooth = GetPrivateProfileIntW(L"Smooth", L"AutoSmooth", 1, iniPath.c_str()) != 0;

    cfg.autoMinMs = ReadIniFloat(L"Smooth", L"AutoMinMs", 100.0f, iniPath.c_str());
    if (cfg.autoMinMs < 20.0f) cfg.autoMinMs = 20.0f;
    if (cfg.autoMinMs > 200.0f) cfg.autoMinMs = 200.0f;

    cfg.autoMaxMs = ReadIniFloat(L"Smooth", L"AutoMaxMs", 200.0f, iniPath.c_str());
    if (cfg.autoMaxMs < cfg.autoMinMs) cfg.autoMaxMs = cfg.autoMinMs;
    if (cfg.autoMaxMs > 250.0f) cfg.autoMaxMs = 250.0f;

    cfg.smoothTimeMs = ReadIniFloat(L"Smooth", L"SmoothTimeMs", 100.0f, iniPath.c_str());
    if (cfg.smoothTimeMs < 10.0f) cfg.smoothTimeMs = 10.0f;
    if (cfg.smoothTimeMs > 300.0f) cfg.smoothTimeMs = 300.0f;

    cfg.maxSmoothDist = ReadIniFloat(L"Smooth", L"MaxSmoothDist", 128.0f, iniPath.c_str());
    if (cfg.maxSmoothDist < 8.0f) cfg.maxSmoothDist = 8.0f;
    if (cfg.maxSmoothDist > 512.0f) cfg.maxSmoothDist = 512.0f;

    cfg.minSmoothDist = ReadIniFloat(L"Smooth", L"MinSmoothDist", 0.25f, iniPath.c_str());
    if (cfg.minSmoothDist < 0.0f) cfg.minSmoothDist = 0.0f;
    if (cfg.minSmoothDist > 10.0f) cfg.minSmoothDist = 10.0f;

    cfg.antiWallClip = GetPrivateProfileIntW(L"Smooth", L"AntiWallClip", 1, iniPath.c_str()) != 0;
    cfg.wallClipExtent = ReadIniFloat(L"Smooth", L"WallClipExtent", 0.0f, iniPath.c_str());
    if (cfg.wallClipExtent < 0.0f) cfg.wallClipExtent = 0.0f;
    if (cfg.wallClipExtent > 12.0f) cfg.wallClipExtent = 12.0f;

    cfg.smoothVertical = GetPrivateProfileIntW(L"Smooth", L"SmoothVertical", 1, iniPath.c_str()) != 0;

    wchar_t keyBuf[64] = {};
    GetPrivateProfileStringW(L"Smooth", L"ToggleKey", L"F9", keyBuf, 64, iniPath.c_str());
    cfg.toggleVk = ParseHotkey(keyBuf, VK_F9);

    wchar_t reloadBuf[64] = {};
    GetPrivateProfileStringW(L"Smooth", L"ReloadKey", L"F10", reloadBuf, 64, iniPath.c_str());
    cfg.reloadVk = ParseHotkey(reloadBuf, VK_F10);

    cfg.showToggleHint = GetPrivateProfileIntW(L"Smooth", L"ShowToggleHint", 1, iniPath.c_str()) != 0;
    cfg.debugLog = GetPrivateProfileIntW(L"Smooth", L"DebugLog", 0, iniPath.c_str()) != 0;
    cfg.verboseLog = GetPrivateProfileIntW(L"Smooth", L"VerboseLog", 0, iniPath.c_str()) != 0;

    if (!isReload) {
        InitDebugLog(cfg.debugLog);
    } else {
        WinLockGuard lk(g_logLock);
        g_logEnabled = cfg.debugLog;
        if (g_logPath.empty()) {
            g_logPath = GetDllDirectory() + L"\\Swat4Smooth.log";
        }
        if (g_logEnabled && !g_logFile) {
            g_logFile = _wfopen(g_logPath.c_str(), L"a");
            if (g_logFile) {
                std::setvbuf(g_logFile, nullptr, _IOFBF, 8192);
            }
        } else if (!g_logEnabled && g_logFile) {
            std::fflush(g_logFile);
            std::fclose(g_logFile);
            g_logFile = nullptr;
        }
    }
    return cfg;
}

void InitDebugLog(bool enabled) {
    WinLockGuard lk(g_logLock);
    g_logEnabled = enabled;
    g_logPath = GetDllDirectory() + L"\\Swat4Smooth.log";
    if (g_logFile) {
        std::fflush(g_logFile);
        std::fclose(g_logFile);
        g_logFile = nullptr;
    }
    if (g_logEnabled) {
        g_logFile = _wfopen(g_logPath.c_str(), L"w");
        if (g_logFile) {
            std::setvbuf(g_logFile, nullptr, _IOFBF, 8192);
            SYSTEMTIME st{};
            GetLocalTime(&st);
            std::fprintf(g_logFile, "[%04u-%02u-%02u %02u:%02u:%02u] Swat4Smooth v1.6.4 started\n",
                         st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            std::fflush(g_logFile);
        }
    }
}

void DebugLog(const char* fmt, ...) {
    if (!g_logEnabled || !fmt) return;
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    WinLockGuard lk(g_logLock);
    if (!g_logEnabled || !g_logFile) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::fprintf(g_logFile, "[%02u:%02u:%02u.%03u] %s\n",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
}

void FlushDebugLog() {
    WinLockGuard lk(g_logLock);
    if (g_logFile) {
        std::fflush(g_logFile);
    }
}

void CloseDebugLog() {
    WinLockGuard lk(g_logLock);
    if (g_logFile) {
        std::fflush(g_logFile);
        std::fclose(g_logFile);
        g_logFile = nullptr;
    }
}

} // namespace swat4smooth
