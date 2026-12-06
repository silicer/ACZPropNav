// ACZPropNav - VERSION.dll proxy loader (alternative injection vector).
//
// acz.exe imports three named exports from VERSION.dll (GetFileVersionInfoW,
// GetFileVersionInfoSizeW, VerQueryValueW). VERSION.dll is *not* a KnownDLL on
// current Windows, so a VERSION.dll placed next to acz.exe wins the load -- the
// same trick as the XINPUT1_4 proxy, with an even smaller call surface.
//
// It forwards the whole 17-entry export table of the real DLL: the three
// functions the game uses are plain lazy forwarders with checked signatures
// (from winver.h), the low-traffic/awkward ones (variadic-ish 8-argument
// VerFindFile/VerInstallFile, the Ex variants, the forwarded VerLanguageName
// pair) are argument-transparent `jmp real` thunks.
//
// The mod itself is injected exactly as in the XInput proxy: ACZPropNav.dll is
// loaded from this DLL's directory and AczCoreRun() is called.
#include <windows.h>

#include "proxy_common.h"

// ---------------------------------------------------------------------------
// Lazy caches for the functions acz.exe actually imports.
// ---------------------------------------------------------------------------
static void* g_slotGetFileVersionInfoW = nullptr;
static void* g_slotGetFileVersionInfoA = nullptr;
static void* g_slotGetFileVersionInfoSizeW = nullptr;
static void* g_slotGetFileVersionInfoSizeA = nullptr;
static void* g_slotVerQueryValueW = nullptr;
static void* g_slotVerQueryValueA = nullptr;

// ---------------------------------------------------------------------------
// Argument-transparent thunks for the remaining exports.
//
// Fast path touches only %rax; if the slot is not yet primed, the cold path
// saves volatile argument registers across AczResolveVersionByIndex and tail-jumps.
// ---------------------------------------------------------------------------
extern "C" void* g_slotGetFileVersionInfoByHandle = nullptr;
extern "C" void* g_slotGetFileVersionInfoExA = nullptr;
extern "C" void* g_slotGetFileVersionInfoExW = nullptr;
extern "C" void* g_slotGetFileVersionInfoSizeExA = nullptr;
extern "C" void* g_slotGetFileVersionInfoSizeExW = nullptr;
extern "C" void* g_slotVerFindFileA = nullptr;
extern "C" void* g_slotVerFindFileW = nullptr;
extern "C" void* g_slotVerInstallFileA = nullptr;
extern "C" void* g_slotVerInstallFileW = nullptr;
extern "C" void* g_slotVerLanguageNameA = nullptr;
extern "C" void* g_slotVerLanguageNameW = nullptr;

namespace {
struct VersionThunkItem {
    const char* name;
    void* volatile* slot;
};
const VersionThunkItem kVersionThunks[11] = {
    {"GetFileVersionInfoByHandle", &g_slotGetFileVersionInfoByHandle},
    {"GetFileVersionInfoExA", &g_slotGetFileVersionInfoExA},
    {"GetFileVersionInfoExW", &g_slotGetFileVersionInfoExW},
    {"GetFileVersionInfoSizeExA", &g_slotGetFileVersionInfoSizeExA},
    {"GetFileVersionInfoSizeExW", &g_slotGetFileVersionInfoSizeExW},
    {"VerFindFileA", &g_slotVerFindFileA},
    {"VerFindFileW", &g_slotVerFindFileW},
    {"VerInstallFileA", &g_slotVerInstallFileA},
    {"VerInstallFileW", &g_slotVerInstallFileW},
    {"VerLanguageNameA", &g_slotVerLanguageNameA},
    {"VerLanguageNameW", &g_slotVerLanguageNameW},
};
}  // namespace

extern "C" __attribute__((used, noinline)) void* AczResolveVersionByIndex(unsigned int idx) {
    if (idx >= sizeof(kVersionThunks) / sizeof(kVersionThunks[0])) return nullptr;
    return aczproxy::ExportCached(kVersionThunks[idx].slot, 0, kVersionThunks[idx].name);
}

#define ACZ_VERSION_THUNK(sym, slot, idx)                                            \
    extern "C" __attribute__((naked, noinline)) void sym(void) {                     \
        __asm__ __volatile__(                                                        \
            "mov " #slot "(%rip), %rax\n\t"                                          \
            "test %rax, %rax\n\t"                                                    \
            "je 1f\n\t"                                                              \
            "jmp *%rax\n\t"                                                          \
            "1:\n\t"                                                                 \
            "sub $0x88, %rsp\n\t"                                                    \
            "mov %rcx, 0x20(%rsp)\n\t"                                               \
            "mov %rdx, 0x28(%rsp)\n\t"                                               \
            "mov %r8,  0x30(%rsp)\n\t"                                               \
            "mov %r9,  0x38(%rsp)\n\t"                                               \
            "movdqu %xmm0, 0x40(%rsp)\n\t"                                           \
            "movdqu %xmm1, 0x50(%rsp)\n\t"                                           \
            "movdqu %xmm2, 0x60(%rsp)\n\t"                                           \
            "movdqu %xmm3, 0x70(%rsp)\n\t"                                           \
            "mov $" #idx ", %ecx\n\t"                                                \
            "call AczResolveVersionByIndex\n\t"                                      \
            "movdqu 0x40(%rsp), %xmm0\n\t"                                           \
            "movdqu 0x50(%rsp), %xmm1\n\t"                                           \
            "movdqu 0x60(%rsp), %xmm2\n\t"                                           \
            "movdqu 0x70(%rsp), %xmm3\n\t"                                           \
            "mov 0x20(%rsp), %rcx\n\t"                                               \
            "mov 0x28(%rsp), %rdx\n\t"                                               \
            "mov 0x30(%rsp), %r8\n\t"                                                \
            "mov 0x38(%rsp), %r9\n\t"                                                \
            "add $0x88, %rsp\n\t"                                                    \
            "test %rax, %rax\n\t"                                                    \
            "je 2f\n\t"                                                              \
            "jmp *%rax\n\t"                                                          \
            "2:\n\t"                                                                 \
            "xor %eax, %eax\n\t"                                                     \
            "ret\n\t");                                                              \
    }

ACZ_VERSION_THUNK(VerFwd_GetFileVersionInfoByHandle, g_slotGetFileVersionInfoByHandle, 0)
ACZ_VERSION_THUNK(VerFwd_GetFileVersionInfoExA, g_slotGetFileVersionInfoExA, 1)
ACZ_VERSION_THUNK(VerFwd_GetFileVersionInfoExW, g_slotGetFileVersionInfoExW, 2)
ACZ_VERSION_THUNK(VerFwd_GetFileVersionInfoSizeExA, g_slotGetFileVersionInfoSizeExA, 3)
ACZ_VERSION_THUNK(VerFwd_GetFileVersionInfoSizeExW, g_slotGetFileVersionInfoSizeExW, 4)
ACZ_VERSION_THUNK(VerFwd_VerFindFileA, g_slotVerFindFileA, 5)
ACZ_VERSION_THUNK(VerFwd_VerFindFileW, g_slotVerFindFileW, 6)
ACZ_VERSION_THUNK(VerFwd_VerInstallFileA, g_slotVerInstallFileA, 7)
ACZ_VERSION_THUNK(VerFwd_VerInstallFileW, g_slotVerInstallFileW, 8)
ACZ_VERSION_THUNK(VerFwd_VerLanguageNameA, g_slotVerLanguageNameA, 9)
ACZ_VERSION_THUNK(VerFwd_VerLanguageNameW, g_slotVerLanguageNameW, 10)

// ---------------------------------------------------------------------------
// Checked forwarders for the hot exports. Signatures intentionally match
// winver.h, so the compiler verifies them against the real declarations.
// ---------------------------------------------------------------------------
extern "C" BOOL WINAPI GetFileVersionInfoW(LPCWSTR lptstrFilename, DWORD dwHandle,
                                           DWORD dwLen, LPVOID lpData) {
    typedef BOOL(WINAPI * Fn)(LPCWSTR, DWORD, DWORD, LPVOID);
    Fn fn = reinterpret_cast<Fn>(
        aczproxy::ExportCached(&g_slotGetFileVersionInfoW, 9, "GetFileVersionInfoW"));
    if (fn == nullptr) return FALSE;
    return fn(lptstrFilename, dwHandle, dwLen, lpData);
}

extern "C" BOOL WINAPI GetFileVersionInfoA(LPCSTR lptstrFilename, DWORD dwHandle,
                                           DWORD dwLen, LPVOID lpData) {
    typedef BOOL(WINAPI * Fn)(LPCSTR, DWORD, DWORD, LPVOID);
    Fn fn = reinterpret_cast<Fn>(
        aczproxy::ExportCached(&g_slotGetFileVersionInfoA, 1, "GetFileVersionInfoA"));
    if (fn == nullptr) return FALSE;
    return fn(lptstrFilename, dwHandle, dwLen, lpData);
}

extern "C" DWORD WINAPI GetFileVersionInfoSizeW(LPCWSTR lptstrFilename, LPDWORD lpdwHandle) {
    typedef DWORD(WINAPI * Fn)(LPCWSTR, LPDWORD);
    Fn fn = reinterpret_cast<Fn>(aczproxy::ExportCached(&g_slotGetFileVersionInfoSizeW, 8,
                                                        "GetFileVersionInfoSizeW"));
    if (fn == nullptr) return 0;
    return fn(lptstrFilename, lpdwHandle);
}

extern "C" DWORD WINAPI GetFileVersionInfoSizeA(LPCSTR lptstrFilename, LPDWORD lpdwHandle) {
    typedef DWORD(WINAPI * Fn)(LPCSTR, LPDWORD);
    Fn fn = reinterpret_cast<Fn>(aczproxy::ExportCached(&g_slotGetFileVersionInfoSizeA, 5,
                                                        "GetFileVersionInfoSizeA"));
    if (fn == nullptr) return 0;
    return fn(lptstrFilename, lpdwHandle);
}

extern "C" BOOL WINAPI VerQueryValueW(LPCVOID pBlock, LPCWSTR lpSubBlock,
                                      LPVOID* lplpBuffer, PUINT puLen) {
    typedef BOOL(WINAPI * Fn)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    Fn fn = reinterpret_cast<Fn>(
        aczproxy::ExportCached(&g_slotVerQueryValueW, 17, "VerQueryValueW"));
    if (fn == nullptr) return FALSE;
    return fn(pBlock, lpSubBlock, lplpBuffer, puLen);
}

extern "C" BOOL WINAPI VerQueryValueA(LPCVOID pBlock, LPCSTR lpSubBlock,
                                      LPVOID* lplpBuffer, PUINT puLen) {
    typedef BOOL(WINAPI * Fn)(LPCVOID, LPCSTR, LPVOID*, PUINT);
    Fn fn = reinterpret_cast<Fn>(
        aczproxy::ExportCached(&g_slotVerQueryValueA, 16, "VerQueryValueA"));
    if (fn == nullptr) return FALSE;
    return fn(pBlock, lpSubBlock, lplpBuffer, puLen);
}

// ---------------------------------------------------------------------------
// Bootstrap
// ---------------------------------------------------------------------------

// Prime every thunk slot from the real DLL (by export name -- all 17 exports
// of VERSION.dll are named, so no ordinal lookups are needed here).
static void PrimeVersionSlots() {
    for (size_t i = 0; i < sizeof(kVersionThunks) / sizeof(kVersionThunks[0]); ++i) {
        void* p = aczproxy::Export(0, kVersionThunks[i].name);
        if (p != nullptr) InterlockedExchangePointer(kVersionThunks[i].slot, p);
    }
}

static DWORD WINAPI LoaderThread(LPVOID) {
    aczproxy::RunWorker(L"ACZPropNav.dll");
    return 0;
}

extern "C" BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    return aczproxy::HandleDllMain(hinstDLL, fdwReason, lpvReserved, &LoaderThread,
                                   L"version.dll", &PrimeVersionSlots);
}
