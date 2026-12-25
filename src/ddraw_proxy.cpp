#include "config.h"
#include "smooth_hook.h"
#include "win_lock.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>

namespace swat4smooth {
HMODULE g_selfModule = nullptr;
}

using namespace swat4smooth;

// ============================================================================
// Real system ddraw.dll export function pointers (extern "C" for asm stubs)
// ============================================================================
extern "C" {
void* g_fn_AcquireDDThreadLock = nullptr;
void* g_fn_CompleteCreateSysmemSurface = nullptr;
void* g_fn_D3DParseUnknownCommand = nullptr;
void* g_fn_DDGetAttachedSurfaceLcl = nullptr;
void* g_fn_DDInternalLock = nullptr;
void* g_fn_DDInternalUnlock = nullptr;
void* g_fn_DSoundHelp = nullptr;
void* g_fn_DirectDrawCreate = nullptr;
void* g_fn_DirectDrawCreateClipper = nullptr;
void* g_fn_DirectDrawCreateEx = nullptr;
void* g_fn_DirectDrawEnumerateA = nullptr;
void* g_fn_DirectDrawEnumerateExA = nullptr;
void* g_fn_DirectDrawEnumerateExW = nullptr;
void* g_fn_DirectDrawEnumerateW = nullptr;
void* g_fn_DllCanUnloadNow = nullptr;
void* g_fn_DllGetClassObject = nullptr;
void* g_fn_GetDDSurfaceLocal = nullptr;
void* g_fn_GetOLEThunkData = nullptr;
void* g_fn_GetSurfaceFromDC = nullptr;
void* g_fn_RegisterSpecialCase = nullptr;
void* g_fn_ReleaseDDThreadLock = nullptr;
void* g_fn_SetAppCompatData = nullptr;

void __cdecl EnsureRealDDrawLoaded();
}

namespace {

HMODULE g_realDDraw = nullptr;
WinLock g_ddrawLock;
bool g_isClientProcess = true;
PVOID g_ldrCookie = nullptr;

// ntdll LdrRegisterDllNotification minimal ABI declarations (Win7+)
struct MyUnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};
struct MyLdrDllLoadedData {
    ULONG Flags;
    const MyUnicodeString* FullDllName;
    const MyUnicodeString* BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};
union MyLdrDllNotificationData {
    MyLdrDllLoadedData Loaded;
    MyLdrDllLoadedData Unloaded;
};
using FnLdrDllNotification = VOID (CALLBACK*)(ULONG Reason, const MyLdrDllNotificationData* Data, PVOID Context);
using FnLdrRegisterDllNotification = LONG (NTAPI*)(ULONG Flags, FnLdrDllNotification Callback, PVOID Context, PVOID* Cookie);
using FnLdrUnregisterDllNotification = LONG (NTAPI*)(PVOID Cookie);

inline wchar_t AsciiLowerW(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

bool UnicodeStringEqualsI(const MyUnicodeString* us, const wchar_t* lit) noexcept {
    if (!us || !us->Buffer || !lit) return false;
    const size_t n = us->Length / sizeof(wchar_t);
    size_t i = 0;
    for (; i < n && lit[i] != L'\0'; ++i) {
        if (AsciiLowerW(us->Buffer[i]) != AsciiLowerW(lit[i])) return false;
    }
    return (i == n && lit[i] == L'\0');
}

bool ContainsI(const std::wstring& hay, const wchar_t* needle) noexcept {
    if (!needle || !needle[0]) return false;
    const size_t nlen = std::wcslen(needle);
    if (hay.size() < nlen) return false;
    for (size_t i = 0; i + nlen <= hay.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (AsciiLowerW(hay[i + j]) != AsciiLowerW(needle[j])) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

bool DetectClientProcess() noexcept {
    wchar_t exePath[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return true;
    std::wstring s(exePath, n);
    size_t slash = s.find_last_of(L"\\/");
    std::wstring base = (slash != std::wstring::npos) ? s.substr(slash + 1) : s;
    // Never hook dedicated server or SDK tools even if ddraw.dll sits in the same System dir
    if (ContainsI(base, L"dedicatedserver") ||
        ContainsI(base, L"ucc.exe") ||
        ContainsI(base, L"swated.exe") ||
        ContainsI(base, L"shaderpackager") ||
        ContainsI(base, L"createlocalization")) {
        return false;
    }
    return true;
}

// Resolve export directly from PE Export Address Table so Windows apphelp.dll shims
// cannot redirect GetProcAddress back into our proxy DLL.
void* ResolveRealModuleExport(HMODULE mod, const char* funcName) {
    if (!mod || !funcName) return nullptr;
    const auto* base = reinterpret_cast<const uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) {
        return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
    }
    const IMAGE_DATA_DIRECTORY& expData = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (expData.VirtualAddress == 0 || expData.Size == 0) {
        return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
    }
    const auto* expDir = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + expData.VirtualAddress);
    const auto* nameRvas = reinterpret_cast<const DWORD*>(base + expDir->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + expDir->AddressOfNameOrdinals);
    const auto* funcRvas = reinterpret_cast<const DWORD*>(base + expDir->AddressOfFunctions);

    for (DWORD i = 0; i < expDir->NumberOfNames; ++i) {
        const char* curName = reinterpret_cast<const char*>(base + nameRvas[i]);
        if (std::strcmp(curName, funcName) == 0) {
            const WORD ordIdx = ordinals[i];
            if (ordIdx >= expDir->NumberOfFunctions) break;
            const DWORD rva = funcRvas[ordIdx];
            if (rva >= expData.VirtualAddress && rva < expData.VirtualAddress + expData.Size) {
                return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
            }
            return const_cast<uint8_t*>(base + rva);
        }
    }
    return reinterpret_cast<void*>(GetProcAddress(mod, funcName));
}

VOID CALLBACK OnLdrDllNotification(ULONG Reason, const MyLdrDllNotificationData* Data, PVOID /*Context*/) {
    if (!g_isClientProcess || Reason != 1 /* LDR_DLL_NOTIFICATION_REASON_LOADED */ || !Data || !Data->Loaded.BaseDllName) {
        return;
    }
    if (AreSmoothHooksActive()) return;
    // Install on main thread as soon as WinDrv.dll or D3DDrv.dll finishes loading
    // (at this point Core.dll & Engine.dll are already initialized and game loop hasn't ticked yet)
    if (UnicodeStringEqualsI(Data->Loaded.BaseDllName, L"WinDrv.dll") ||
        UnicodeStringEqualsI(Data->Loaded.BaseDllName, L"D3DDrv.dll")) {
        TryInstallSmoothHooks();
    }
}

void RegisterDllLoadWatcher() {
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (!hNtdll) return;
    auto fnReg = reinterpret_cast<FnLdrRegisterDllNotification>(
        GetProcAddress(hNtdll, "LdrRegisterDllNotification"));
    if (fnReg) {
        fnReg(0, &OnLdrDllNotification, nullptr, &g_ldrCookie);
    }
}

void UnregisterDllLoadWatcher() {
    if (!g_ldrCookie) return;
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (hNtdll) {
        auto fnUnreg = reinterpret_cast<FnLdrUnregisterDllNotification>(
            GetProcAddress(hNtdll, "LdrUnregisterDllNotification"));
        if (fnUnreg) {
            fnUnreg(g_ldrCookie);
        }
    }
    g_ldrCookie = nullptr;
}

} // namespace

extern "C" void __cdecl EnsureRealDDrawLoaded() {
    if (g_realDDraw) return;
    WinLockGuard lk(g_ddrawLock);
    if (g_realDDraw) return;

    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring sysPath = std::wstring(sysDir) + L"\\ddraw.dll";
    g_realDDraw = LoadLibraryW(sysPath.c_str());
    if (!g_realDDraw) return;

    g_fn_AcquireDDThreadLock = ResolveRealModuleExport(g_realDDraw, "AcquireDDThreadLock");
    g_fn_CompleteCreateSysmemSurface = ResolveRealModuleExport(g_realDDraw, "CompleteCreateSysmemSurface");
    g_fn_D3DParseUnknownCommand = ResolveRealModuleExport(g_realDDraw, "D3DParseUnknownCommand");
    g_fn_DDGetAttachedSurfaceLcl = ResolveRealModuleExport(g_realDDraw, "DDGetAttachedSurfaceLcl");
    g_fn_DDInternalLock = ResolveRealModuleExport(g_realDDraw, "DDInternalLock");
    g_fn_DDInternalUnlock = ResolveRealModuleExport(g_realDDraw, "DDInternalUnlock");
    g_fn_DSoundHelp = ResolveRealModuleExport(g_realDDraw, "DSoundHelp");
    g_fn_DirectDrawCreate = ResolveRealModuleExport(g_realDDraw, "DirectDrawCreate");
    g_fn_DirectDrawCreateClipper = ResolveRealModuleExport(g_realDDraw, "DirectDrawCreateClipper");
    g_fn_DirectDrawCreateEx = ResolveRealModuleExport(g_realDDraw, "DirectDrawCreateEx");
    g_fn_DirectDrawEnumerateA = ResolveRealModuleExport(g_realDDraw, "DirectDrawEnumerateA");
    g_fn_DirectDrawEnumerateExA = ResolveRealModuleExport(g_realDDraw, "DirectDrawEnumerateExA");
    g_fn_DirectDrawEnumerateExW = ResolveRealModuleExport(g_realDDraw, "DirectDrawEnumerateExW");
    g_fn_DirectDrawEnumerateW = ResolveRealModuleExport(g_realDDraw, "DirectDrawEnumerateW");
    g_fn_DllCanUnloadNow = ResolveRealModuleExport(g_realDDraw, "DllCanUnloadNow");
    g_fn_DllGetClassObject = ResolveRealModuleExport(g_realDDraw, "DllGetClassObject");
    g_fn_GetDDSurfaceLocal = ResolveRealModuleExport(g_realDDraw, "GetDDSurfaceLocal");
    g_fn_GetOLEThunkData = ResolveRealModuleExport(g_realDDraw, "GetOLEThunkData");
    g_fn_GetSurfaceFromDC = ResolveRealModuleExport(g_realDDraw, "GetSurfaceFromDC");
    g_fn_RegisterSpecialCase = ResolveRealModuleExport(g_realDDraw, "RegisterSpecialCase");
    g_fn_ReleaseDDThreadLock = ResolveRealModuleExport(g_realDDraw, "ReleaseDDThreadLock");
    g_fn_SetAppCompatData = ResolveRealModuleExport(g_realDDraw, "SetAppCompatData");
}

// DirectDrawCreate is imported directly by Swat4.exe and Swat4X.exe.
using FnDirectDrawCreate = HRESULT (WINAPI*)(void* lpGUID, void** lplpDD, void* pUnkOuter);

extern "C" HRESULT WINAPI Proxy_DirectDrawCreate(void* lpGUID, void** lplpDD, void* pUnkOuter) {
    EnsureRealDDrawLoaded();
    if (g_isClientProcess && !AreSmoothHooksActive()) {
        TryInstallSmoothHooks();
    }
    auto fn = reinterpret_cast<FnDirectDrawCreate>(g_fn_DirectDrawCreate);
    return fn ? fn(lpGUID, lplpDD, pUnkOuter) : E_FAIL;
}

// Pure x86 register-and-stack-preserving forwarding trampolines for the other 21 ddraw.dll exports.
#define DEFINE_DDRAW_STUB(name) \
    __asm__( \
        ".section .text\n" \
        ".globl _Proxy_" #name "\n" \
        "_Proxy_" #name ":\n" \
        "    cmp dword ptr [_g_fn_" #name "], 0\n" \
        "    jne 1f\n" \
        "    pushad\n" \
        "    pushfd\n" \
        "    call _EnsureRealDDrawLoaded\n" \
        "    popfd\n" \
        "    popad\n" \
        "    cmp dword ptr [_g_fn_" #name "], 0\n" \
        "    je 2f\n" \
        "1:\n" \
        "    jmp dword ptr [_g_fn_" #name "]\n" \
        "2:\n" \
        "    xor eax, eax\n" \
        "    ret\n" \
    );

DEFINE_DDRAW_STUB(AcquireDDThreadLock)
DEFINE_DDRAW_STUB(CompleteCreateSysmemSurface)
DEFINE_DDRAW_STUB(D3DParseUnknownCommand)
DEFINE_DDRAW_STUB(DDGetAttachedSurfaceLcl)
DEFINE_DDRAW_STUB(DDInternalLock)
DEFINE_DDRAW_STUB(DDInternalUnlock)
DEFINE_DDRAW_STUB(DSoundHelp)
DEFINE_DDRAW_STUB(DirectDrawCreateClipper)
DEFINE_DDRAW_STUB(DirectDrawCreateEx)
DEFINE_DDRAW_STUB(DirectDrawEnumerateA)
DEFINE_DDRAW_STUB(DirectDrawEnumerateExA)
DEFINE_DDRAW_STUB(DirectDrawEnumerateExW)
DEFINE_DDRAW_STUB(DirectDrawEnumerateW)
DEFINE_DDRAW_STUB(DllCanUnloadNow)
DEFINE_DDRAW_STUB(DllGetClassObject)
DEFINE_DDRAW_STUB(GetDDSurfaceLocal)
DEFINE_DDRAW_STUB(GetOLEThunkData)
DEFINE_DDRAW_STUB(GetSurfaceFromDC)
DEFINE_DDRAW_STUB(RegisterSpecialCase)
DEFINE_DDRAW_STUB(ReleaseDDThreadLock)
DEFINE_DDRAW_STUB(SetAppCompatData)

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        g_isClientProcess = DetectClientProcess();
        if (g_isClientProcess) {
            RegisterDllLoadWatcher();
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        UnregisterDllLoadWatcher();
        if (lpReserved == nullptr) {
            UninstallSmoothHooks();
            if (g_realDDraw) {
                FreeLibrary(g_realDDraw);
                g_realDDraw = nullptr;
            }
        } else {
            // Process terminating: flush buffered diagnostic log if enabled
            FlushDebugLog();
        }
    }
    return TRUE;
}
