// dxgi.dll - Forza Horizon 6 cockpit camera tilt proxy + in-process overlay host.
//
// A minimal DXGI proxy installed as a NEW file in the game folder (no files
// already in the folder are modified; the real System32 dxgi.dll is never
// touched). It forwards the two exports the game imports (CreateDXGIFactory1
// and CreateDXGIFactory2, plus CreateDXGIFactory) to the real DXGI, and it
// patches the camera's vtable slot 0x60 in process memory with a hook that
// rotates the look axis around the car's right vector - which tilts ONLY the
// camera, never the car.
//
// The same DLL hosts the overlay panel: the first time the hook fires (the
// game is up and composing the camera) it starts a UI thread that draws the
// FH6 Cam Tool panel and the scanner worker thread. One file, one process.
#include <windows.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cwchar>
#include <cmath>
#include <cstdint>
#include <atomic>
#include <vector>
#include "scanner.h"

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

// version.dll is a core Windows system library (present on every Windows),
// so linking it adds no portability risk.
#include <winver.h>



// Discovers the camera vtables in the running game image (build independent).
int DiscoverCameraVtables(uint32_t* out, int maxOut, uint32_t seedRva);

// The camera vtable RVA for FH6 build 6.483.970.0. This is only a FAST PATH -
// the vtable is discovered at runtime (see DiscoverVtable), so a different
// game build still works without a recompile.
#ifndef FH6_TEST_RVA
#define FH6_TEST_RVA 0x6470640
#endif
static const unsigned long long kVtableRva = FH6_TEST_RVA;

// ---------------------------------------------------------------------------
// Startup diagnostics. The panel only appears once the camera hook fires, so
// without this file a user on an unsupported build would see nothing at all
// and have no way to report it. This log is written unconditionally.
// ---------------------------------------------------------------------------
#if FH6_DIAG
// Startup diagnostics. Deliberately free of the C runtime's printf family:
// MinGW's wide printf mishandles some modifiers, and the game loads this DLL
// during process init - a CRT stack smash there is fatal. Everything here is
// plain Win32 (CreateFileA/WriteFile) with hand-formatted numbers.
static HANDLE g_diag = INVALID_HANDLE_VALUE;

static void DiagOpen()
{
    wchar_t exe[MAX_PATH] = {0};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    wchar_t* slash = wcsrchr(exe, L'\\');
    if (slash) *slash = 0;
    wchar_t wpath[MAX_PATH];
    int n = _snwprintf(wpath, MAX_PATH - 1, L"%s\\fh6camtool_startup.log", exe);
    if (n <= 0) return;
    wpath[MAX_PATH - 1] = 0;
    // Wide path: the game folder can contain characters outside the ANSI code
    // page (non-English Windows user names / library paths). CreateFileA with
    // a UTF-8 conversion would corrupt those and silently lose the log.
    g_diag = CreateFileW(wpath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

static void DiagWrite(const char* text, size_t len)
{
    if (g_diag == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(g_diag, text, (DWORD)len, &written, nullptr);
}

// append "name: value" where value is already narrow
static void DiagLine(const char* name, const char* value)
{
    char buf[1024];
    size_t o = 0;
    for (const char* p = name; *p && o < sizeof(buf) - 2; ++p) buf[o++] = *p;
    if (o < sizeof(buf) - 2) buf[o++] = ' ';
    for (const char* p = value; *p && o < sizeof(buf) - 2; ++p) buf[o++] = *p;
    buf[o++] = '\r'; buf[o++] = '\n';
    DiagWrite(buf, o);
}

static void DiagLineW(const char* name, const wchar_t* value)
{
    if (!value) { DiagLine(name, "(none)"); return; }
    char narrow[900];
    if (!WideCharToMultiByte(CP_UTF8, 0, value, -1, narrow, sizeof(narrow), nullptr, nullptr)) {
        DiagLine(name, "(convert failed)");
        return;
    }
    DiagLine(name, narrow);
}

// unsigned decimal, no printf
static void DiagU64(const char* name, unsigned long long v)
{
    char digits[24];
    int i = 0;
    if (!v) digits[i++] = '0';
    while (v && i < 23) { digits[i++] = (char)('0' + (v % 10)); v /= 10; }
    char buf[64];
    size_t o = 0;
    for (const char* p = name; *p && o < sizeof(buf) - 2; ++p) buf[o++] = *p;
    buf[o++] = ' ';
    while (i > 0) buf[o++] = digits[--i];
    buf[o++] = '\r'; buf[o++] = '\n';
    DiagWrite(buf, o);
}

// the game build, as a dotted number
static void DiagVersion(const char* name, DWORD ms, DWORD ls)
{
    char buf[96];
    size_t o = 0;
    for (const char* p = name; *p && o < sizeof(buf) - 2; ++p) buf[o++] = *p;
    unsigned long parts[4] = { HIWORD(ms), LOWORD(ms), HIWORD(ls), LOWORD(ls) };
    for (int i = 0; i < 4; i++) {
        if (i) buf[o++] = '.';
        unsigned long v = parts[i];
        char d[12]; int k = 0;
        if (!v) d[k++] = '0';
        while (v && k < 11) { d[k++] = (char)('0' + (v % 10)); v /= 10; }
        while (k > 0) buf[o++] = d[--k];
    }
    buf[o++] = '\r'; buf[o++] = '\n';
    DiagWrite(buf, o);
}
#endif // FH6_DIAG

#if !FH6_DIAG
static void DiagOpen() {}
static void DiagLine(const char*, const char*) {}
static void DiagLineW(const char*, const wchar_t*) {}
static void DiagU64(const char*, unsigned long long) {}
static void DiagVersion(const char*, DWORD, DWORD) {}
#endif

// Public wrapper so overlay/scanner code can leave breadcrumbs in the startup
// log before their own log file exists.
void ProxyDiag(const char* text) { DiagLine(text ? text : "", ""); }

typedef void* (*Slot60Fn)(void* self, void* dest);
static Slot60Fn g_orig60 = nullptr;
// The original compose function of the vtable a camera object belongs to
// (every camera class has its own).
static void* OriginalForObject(void* obj);
static std::atomic<bool> g_bootstrapped{ false };

// Call the original compose of THIS object's own vtable. g_orig60 belongs to
// the first patched vtable; calling it for a different camera class would pass
// a mismatched `this` and crash the game.
static void* CallOriginalCompose(void* self, void* dest)
{
    void* orig = OriginalForObject(self);
    if (!orig) orig = (void*)g_orig60;
    if (!orig) return nullptr;
    return ((Slot60Fn)orig)(self, dest);
}

// Start the overlay panel + scanner worker on first hook call.
static void BootstrapUi()
{
    ProxyDiag("bootstrap: begin");
    // Overlay FIRST, so its log file exists before the scanner writes to it.
    HANDLE th = CreateThread(nullptr, 0, OverlayThreadMain, nullptr, 0, nullptr);
    if (th) CloseHandle(th);                 // detached; UI thread runs until WM_DESTROY
    ProxyDiag("bootstrap: overlay thread created");

    // Wait (briefly) for the overlay to open its log, then start the scanner.
    int waited = 0;
    while (!ScannerLogReady() && waited < 1000) { Sleep(5); waited += 5; }
    ProxyDiag(ScannerLogReady() ? "bootstrap: overlay log ready"
                                : "bootstrap: overlay log NOT ready (continuing)");

    ScannerLateInit();                       // scanner worker (re-applies offsets)
    ProxyDiag("bootstrap: scanner thread created");
}



// Escape hatch: if a pointer chain in the camera object points at dead/
// half-built memory (out-of-car loading, freshly allocated scene objects),
// we must not blindly dereference it. VirtualQuery tells us if the region
// is committed and readable; if any test fails, we fall back to world-up.
static bool MemReadable(const void* p, size_t n)
{
    const BYTE* base = (const BYTE*)p;
    const BYTE* end  = base + n;
    for (const BYTE* cur = base; cur < end; )
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(cur, &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT) return false;
        DWORD pr = mbi.Protect;
        if (pr & (PAGE_GUARD | PAGE_NOACCESS)) return false;
        if (!(pr & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                    PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            return false;
        cur = (const BYTE*)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

// Which chase camera the hook last saw compose. Set from the camera object's
// own class tag at +0x610, so it is exact and needs no slot/vote heuristics.
static std::atomic<int>   g_proxyChase{ 0 };
static volatile DWORD     g_proxyChaseAt = 0;
static std::atomic<void*> g_chaseCamObj{ nullptr };  // live follow-camera object (world-position car detection)
int ProxyChaseVariant()
{
    DWORD age = GetTickCount() - g_proxyChaseAt;
    return age < 600 ? g_proxyChase.load() : 0;
}
void* ProxyChaseCameraObject()
{
    DWORD age = GetTickCount() - g_proxyChaseAt;
    return age < 600 ? g_chaseCamObj.load() : nullptr;
}




// ---- inline code hook on the chase compose thunk -------------------------
// The chase camera's vtable slot 0x60 is a tiny thunk:
//   push rbx; sub rsp,0x20; mov rcx,[rcx+0x76e0]; ...; call [rax+0x380]; ...
// We detour its first 6 bytes through a trampoline (the original 6 bytes +
// jmp back), running our field write first. Vtable patching terminates the
// game; code patching does not (verified with a 15s no-op detour).
// The C write function lives in overlay.cpp (ChaseInlineWrite).
extern "C" void ChaseInlineWrite(void);
extern "C" void* g_chaseTramp = nullptr;
// Naked hook: save volatile regs, call our (minimal) write function, restore,
// then jump to the address stored in g_thunkPlus6. Marked naked so no compiler
// prologue/epilogue interferes with the stack layout.
__attribute__((naked)) void ChaseInlineHook()
{
    __asm__ __volatile__(
        // DIAGNOSTIC: pure no-op detour. The trampoline already executed the
        // original 6-byte prologue; jumping straight back reproduces stock
        // behaviour exactly. If the game survives, code patching is safe and
        // the crash is inside ChaseInlineWrite; if it dies, the game detects
        // the code modification itself.
        "jmp *g_thunkPlus6(%rip)\n"
    );
}
static volatile long s_inlineInstalled = 0;
static uintptr_t s_inlineThunk = 0;
volatile uintptr_t g_thunkPlus6 __attribute__((used)) = 0;

bool ProxyInstallInlineHook(void* camObj)
{
    if (InterlockedCompareExchange(&s_inlineInstalled, 0, 0) != 0) return true;
    SLog("chase: inline hook called camObj=%p\n", camObj);
    if (!camObj || !MemReadable(camObj, 8)) { SLog("chase: inline hook reject - camObj null/unreadable\n"); return false; }
    void* vt = nullptr; memcpy(&vt, camObj, 8);
    if (!vt || !MemReadable((void*)((BYTE*)vt + 0x60), 8)) { SLog("chase: inline hook reject - vt invalid\n"); return false; }
    uintptr_t thunk = 0; memcpy(&thunk, (BYTE*)vt + 0x60, 8);
    if (!thunk) { SLog("chase: inline hook reject - thunk null\n"); return false; }
    SLog("chase: inline hook thunk=%p\n", (void*)thunk);
    unsigned char orig[32]; SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (void*)thunk, orig, sizeof(orig), &got)) { SLog("chase: inline hook reject - ReadProcessMemory fail\n"); return false; }
    if (got < 8) { SLog("chase: inline hook reject - got %zu < 8\n", got); return false; }
    SLog("chase: inline hook thunk bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
         orig[0],orig[1],orig[2],orig[3],orig[4],orig[5],orig[6],orig[7],orig[8],orig[9],orig[10],orig[11]);
    // Already detoured?
    if (orig[0] == 0xE9) { s_inlineInstalled = 1; s_inlineThunk = thunk; return true; }
    // Exact thunk layout (verified from the game EXE):
    //   40 53             push rbx
    //   48 83 ec 20       sub rsp,0x20
    //   48 8b 89 e0 76 .. mov rcx,[rcx+0x76e0]
    //   48 8b da          mov rbx,rdx        <- clean instruction boundary at 16
    //   48 8b 01          mov rax,[rcx]
    //   ff 90 ..          call [rax+...]
    // Copy exactly 16 whole bytes and use the same absolute-jmp technique as
    // the proven ntdll filehook (FF 25 00 00 00 00 + addr64 + 2 NOPs). A short
    // E9 rel32 patch is not reliable here.
    const size_t patchLen = 16;
    if (!(orig[0] == 0x40 && orig[1] == 0x53 && orig[2] == 0x48 && orig[3] == 0x83 &&
          orig[4] == 0xEC && orig[5] == 0x20 && orig[6] == 0x48 && orig[7] == 0x8B &&
          orig[8] == 0x89 && orig[13] == 0x48 && orig[14] == 0x8B && orig[15] == 0xDA))
    { SLog("chase: inline hook reject - unexpected thunk layout\n"); return false; }
    SLog("chase: inline hook patchLen=%zu\n", patchLen);
    // Allocate trampoline NEAR the thunk so thunk?trampoline is a short rel32 jump.
    unsigned char* tramp = nullptr;
    for (long long delta = 0x1000; delta <= 0x70000000LL && !tramp; delta += 0x1000000)
    {
        unsigned long long pref = ((unsigned long long)thunk & ~0xFFFFULL) - (unsigned long long)delta;
        tramp = (unsigned char*)VirtualAlloc((void*)pref, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    }
    if (!tramp) { SLog("chase: inline hook reject - VirtualAlloc fail\n"); return false; }
    SLog("chase: inline hook tramp=%p thunk=%p delta=%lld\n", (void*)tramp, (void*)thunk, (long long)((unsigned char*)tramp - (unsigned char*)thunk));
    // trampoline layout:
    //   orig5 (5 bytes) - original thunk prologue (push rbx; sub rsp,0x20)
    //   jmp [rip+0]     (6 bytes) - FF 25 00 00 00 00
    //   addr64(ChaseInlineHook) (8 bytes) - read by jmp [rip+0]
    unsigned char tbuf[64]; int n = 0;
    memcpy(tbuf + n, orig, patchLen); n += (int)patchLen;
    tbuf[n++] = 0xFF; tbuf[n++] = 0x25; tbuf[n++] = 0; tbuf[n++] = 0; tbuf[n++] = 0; tbuf[n++] = 0;
    unsigned long long backAddr = thunk + patchLen;
    memcpy(tbuf + n, &backAddr, 8); n += 8;
    memcpy(tramp, tbuf, n);
    FlushInstructionCache(GetCurrentProcess(), tramp, n);
    // Patch thunk with the same absolute jmp used by filehook: FF 25 + addr64
    // + 2 NOPs, filling all 16 copied bytes (no partial instruction residue).
    unsigned char patch[16] = { 0 };
    patch[0] = 0xFF; patch[1] = 0x25;
    unsigned long long hookAddr = (unsigned long long)&ChaseInlineHook;
    memcpy(patch + 6, &hookAddr, 8);
    patch[14] = 0x90; patch[15] = 0x90;
    // CRITICAL: set the jump-back target BEFORE patching the thunk, else the
    // game can compose in the window and `jmp *g_thunkPlus6` goes to NULL.
    g_thunkPlus6 = thunk + patchLen;
    s_inlineThunk = thunk;
    DWORD old = 0;
    if (!VirtualProtect((void*)thunk, patchLen, PAGE_EXECUTE_READWRITE, &old)) { SLog("chase: inline hook reject - VirtualProtect fail\n"); VirtualFree(tramp, 0, MEM_RELEASE); return false; }
    SLog("chase: inline hook VP ok\n");
    memcpy((void*)thunk, patch, patchLen);
    SLog("chase: inline hook memcpy ok\n");
    VirtualProtect((void*)thunk, patchLen, old, &old);
    SLog("chase: inline hook VP restore ok\n");
    FlushInstructionCache(GetCurrentProcess(), (void*)thunk, patchLen);
    s_inlineInstalled = 1;
    SLog("chase: inline compose hook INSTALLED thunk=%p tramp=%p thunk+%zu=%p\n", (void*)thunk, (void*)tramp, patchLen, (void*)g_thunkPlus6);
    return true;
}

// Vtables we have surgically patched for the chase cameras. A chase object is
// recognised here by its vtable identity, NOT by the +0x610 class tag: a tag
// mismatch used to fall through to the driver-camera field path, which the
// comments below warn corrupts chase objects (and crashed the game).
static std::atomic<uintptr_t> s_chaseVts[16];
static std::atomic<int>       s_chaseVtCount{ 0 };

static bool IsChaseVtable(void* vt)
{
    if (!vt) return false;
    const int n = s_chaseVtCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (s_chaseVts[i].load(std::memory_order_relaxed) == (uintptr_t)vt)
            return true;
    return false;
}

// Hot-path object cache: classify each camera object once (vtable/tag/mode/orig)
// so the per-frame compose callback does no VirtualQuery/string/scan work.
// Camera objects are long-lived per class; the cache is keyed on (obj, vtable)
// so a freed/reused slot is re-classified if its vtable changes.
struct HookObjCache
{
    void* obj;
    void* vt;
    void* orig;
    char  mode[32];
    unsigned char kind;   // 1 = chase, 2 = driver camera, 3 = other camera
};
static HookObjCache s_hookObjCache[32];
static int s_hookObjNext = 0;

static HookObjCache* FindHookObj(void* obj, void* vt)
{
    for (int i = 0; i < 32; i++)
        if (s_hookObjCache[i].kind && s_hookObjCache[i].obj == obj && s_hookObjCache[i].vt == vt)
            return &s_hookObjCache[i];
    return nullptr;
}
static HookObjCache* AddHookObj(void* obj, void* vt, void* orig, const char* mode, unsigned char kind)
{
    int slot = -1;
    for (int i = 0; i < 32; i++)
        if (!s_hookObjCache[i].kind) { slot = i; break; }
    if (slot < 0) slot = (s_hookObjNext++) & 31;
    HookObjCache& c = s_hookObjCache[slot];
    c.obj = obj; c.vt = vt; c.orig = orig; c.kind = kind;
    if (mode) strncpy_s(c.mode, sizeof(c.mode), mode, _TRUNCATE);
    else c.mode[0] = 0;
    return &c;
}

static void* ChaseComposeFast(void* self, void* dest, void* orig)
{
    OverlayChasePreCompose(self, "");
    Slot60Fn call = orig ? (Slot60Fn)orig : g_orig60;
    return call ? call(self, dest) : nullptr;
}

static void* DriverComposeFast(void* self, void* dest, void* orig, const char* mode)
{
    ScannerSetCameraObjectEx(self, mode);
    Slot60Fn call = orig ? (Slot60Fn)orig : g_orig60;
    if (!call) return nullptr;

    float pitch = ScannerTiltRadians(mode);
    if (pitch == 0.0f)
        return call(self, dest);

    // the look axis lives at camera+0x570 (self is live: the game is composing it)
    float* look = (float*)((char*)self + 0x570);
    float saved[4];
    memcpy(saved, look, sizeof(saved));

    // the car's up vector lives at deeper-0x4E0 where
    //   deeper = *(*(camera+0x48) + 0x76E0)
    float up[3] = { 0.0f, 1.0f, 0.0f };
    void* inner = nullptr;
    if (MemReadable((const char*)self + 0x48, sizeof(void*)))
        memcpy(&inner, (const char*)self + 0x48, sizeof(inner));
    void* deeper = nullptr;
    if (inner && MemReadable((const char*)inner + 0x76E0, sizeof(void*)))
        memcpy(&deeper, (const char*)inner + 0x76E0, sizeof(deeper));
    if (deeper && MemReadable((const char*)deeper - 0x4E0, sizeof(up)))
        memcpy(up, (const char*)deeper - 0x4E0, sizeof(up));

    // right = normalize(cross(look, up))
    float rt[3] = {
        look[1] * up[2] - look[2] * up[1],
        look[2] * up[0] - look[0] * up[2],
        look[0] * up[1] - look[1] * up[0]
    };
    float rl = sqrtf(rt[0] * rt[0] + rt[1] * rt[1] + rt[2] * rt[2]);
    if (rl < 1e-5f) return call(self, dest);
    rt[0] /= rl; rt[1] /= rl; rt[2] /= rl;

    // rotate the look axis around the right vector by `pitch`
    float ct = cosf(pitch), st = sinf(pitch);
    float cr[3] = {
        rt[1] * look[2] - rt[2] * look[1],
        rt[2] * look[0] - rt[0] * look[2],
        rt[0] * look[1] - rt[1] * look[0]
    };
    look[0] = look[0] * ct + cr[0] * st;
    look[1] = look[1] * ct + cr[1] * st;
    look[2] = look[2] * ct + cr[2] * st;

    void* ret = call(self, dest);
    memcpy(look, saved, sizeof(saved));   // restore - the game recomputes it next frame anyway
    return ret;
}

static void* __cdecl HookSlot60(void* self, void* dest)
{
    if (!self)
        return g_orig60 ? g_orig60(self, dest) : nullptr;

    // The hook can fire on the game's compose thread before the overlay thread
    // has initialised the scanner/settings (timing differs per PC). Until then
    // behave exactly like the unpatched game.
    if (!g_toolReady.load(std::memory_order_acquire))
        return CallOriginalCompose(self, dest);

    void* selfVt = nullptr;
    memcpy(&selfVt, self, sizeof(selfVt));
    HookObjCache* ce = FindHookObj(self, selfVt);
    if (ce)
    {
        if (ce->kind == 2)
        {
            // Cheap mode check (direct reads) in case the game recycles an
            // object for another interior camera class.
            char modeNow[32] = {0};
            ScannerReadCameraMode(self, modeNow, sizeof(modeNow));
            if (strcmp(modeNow, ce->mode) != 0)
                strncpy_s(ce->mode, sizeof(ce->mode), modeNow, _TRUNCATE);
            return DriverComposeFast(self, dest, ce->orig, ce->mode);
        }
        if (ce->kind == 1)
            return ChaseComposeFast(self, dest, ce->orig);
        Slot60Fn call = (Slot60Fn)ce->orig;
        return call ? call(self, dest) : (g_orig60 ? g_orig60(self, dest) : nullptr);
    }

    // ---- Slow path: first sighting of this object/vtable ----------------
    // Chase vtable fast path (only populated if a chase vtable was patched).
    if (IsChaseVtable(selfVt))
    {
        void* orig = OriginalForObject(self);
        AddHookObj(self, selfVt, orig, "", 1);
        return ChaseComposeFast(self, dest, orig);
    }

    // Chase cameras compose through their own vtable slot 0x60, which is
    // patched just like the driver cameras. Recognise them by class tag
    // BEFORE the driver-oriented gate below can reject them.
    {
        const char* ct = (const char*)self + 0x610;
        if (MemReadable(ct, 16))
        {
            int v = 0;
            if      (memcmp(ct, "FollowLow",  9) == 0) v = 1;
            else if (memcmp(ct, "FollowHigh", 10) == 0) v = 2;
            if (v)
            {
                g_proxyChaseAt = GetTickCount();
                g_proxyChase.store(v);
                g_chaseCamObj.store(self);   // capture the live camera for world-position car detection
                DiagLine("chase: hook saw follow camera", ct);
            }
        }
    }

    // Cheap gate: only camera objects carry a short printable alphanumeric
    // class tag at +0x610 ("Driver", "Hood", "BumperHigh", "FollowHighCam").
    // Real camera class names are >= 3 chars; anything else - UI, scene,
    // physics objects sharing the base-class vtable slot - fails these few
    // comparisons and pays nothing.
    const char* tag = (const char*)self + 0x610;
    if (!MemReadable(tag, 16))
    {
        void* orig = OriginalForObject(self);
        AddHookObj(self, selfVt, orig, "", 3);
        Slot60Fn call = orig ? (Slot60Fn)orig : g_orig60;
        return call ? call(self, dest) : nullptr;
    }
    {
        char c0 = tag[0];
        bool tagOk = false;
        if ((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z'))
        {
            for (int i = 1; i < 16; i++)
            {
                char c = tag[i];
                if (c == 0) { tagOk = (i >= 3); break; }
                if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) break;
            }
        }
        if (!tagOk)
        {
            // DIAG: one line per distinct vtable for objects the tag gate
            // rejects - this is how chase cameras (if they reach the hook at
            // all) and other non-driver objects can be identified at runtime.
            static void* s_diagVtables[64] = { nullptr };
            static int    s_diagCount = 0;
            void* vt = nullptr;
            if (MemReadable(self, sizeof(vt))) memcpy(&vt, self, sizeof(vt));
            bool seen = false;
            for (int i = 0; i < s_diagCount; i++)
                if (s_diagVtables[i] == vt) { seen = true; break; }
            if (!seen && s_diagCount < 64)
            {
                s_diagVtables[s_diagCount++] = vt;
                char raw[17] = {0};
                memcpy(raw, tag, 16);
                SLog("hook: tag-gate reject obj=%p vt=%p raw='%s'\n", self, vt, raw);
            }
            void* orig = OriginalForObject(self);
            AddHookObj(self, selfVt, orig, "", 3);
            Slot60Fn call = orig ? (Slot60Fn)orig : g_orig60;
            return call ? call(self, dest) : nullptr;
        }
    }

    // Which camera class is this? The class name lives inside the object
    // (interior views split into Dash/Cockpit by the scanner's discriminator).
    char mode[32] = {0};
    ScannerReadCameraMode(self, mode, sizeof(mode));

    // Chase cameras have a DIFFERENT, UNKNOWN object layout. Reading or writing
    // driver-camera fields (seat anchor at +0x530, carBase at +0x540) on them
    // corrupts game memory and crashes the game.
    const bool chaseTag = (strcmp(mode, "FollowLowCam") == 0 ||
                           strcmp(mode, "FollowHighCam") == 0 ||
                           strcmp(mode, "FollowExtendedCam") == 0 ||
                           strcmp(mode, "FollowLow") == 0 ||
                           strcmp(mode, "FollowHigh") == 0);
    if (chaseTag)
    {
        void* orig = OriginalForObject(self);
        AddHookObj(self, selfVt, orig, mode, 1);
        return ChaseComposeFast(self, dest, orig);
    }

    // Log every change of the camera ON SCREEN - its class and its anchor.
    // The cockpit has several views (close, far, ...) that may share a class,
    // so the anchor is what tells them apart.
    {
        float seat[4] = {0,0,0,0};
        float cb[4] = {0,0,0,0};
        if (MemReadable((const char*)self + 0x530, sizeof(seat)))
            memcpy(seat, (const char*)self + 0x530, sizeof(seat));
        if (MemReadable((const char*)self + 0x540, sizeof(cb)))
            memcpy(cb, (const char*)self + 0x540, sizeof(cb));
        static char   s_viewTag[32] = {0};
        static void*  s_viewObj = nullptr;
        static float  s_viewSeat[3] = {0,0,0};
        static bool   s_viewHave = false;
        static uintptr_t s_viewVtbls[40] = {0};
        static int    s_viewVtblCount = 0;
        void* vt = nullptr;
        if (MemReadable((const char*)self, sizeof(vt))) memcpy(&vt, self, sizeof(vt));
        bool vtblLogged = false;
        for (int i = 0; i < s_viewVtblCount; i++)
            if (s_viewVtbls[i] == (uintptr_t)vt) { vtblLogged = true; break; }
        if (!vtblLogged && s_viewVtblCount < (int)(sizeof(s_viewVtbls) / sizeof(s_viewVtbls[0])))
            s_viewVtbls[s_viewVtblCount++] = (uintptr_t)vt;
        const bool changed = !vtblLogged ||
            !s_viewHave ||
            s_viewObj != self ||
            strcmp(s_viewTag, mode) != 0 ||
            fabsf(s_viewSeat[0] - seat[0]) > 1e-4f ||
            fabsf(s_viewSeat[1] - seat[1]) > 1e-4f ||
            fabsf(s_viewSeat[2] - seat[2]) > 1e-4f;
        if (changed)
        {
            uintptr_t vtRva = (uintptr_t)vt - (uintptr_t)(void*)GetModuleHandleW(nullptr);
            char line[256];
            snprintf(line, sizeof(line), "VIEW %p class '%s' vtbl %p (rva 0x%llx) seat %.4f %.4f %.4f base %.4f %.4f %.4f",
                     (void*)self, mode, vt, (unsigned long long)vtRva,
                     (double)seat[0], (double)seat[1], (double)seat[2],
                     (double)cb[0], (double)cb[1], (double)cb[2]);
            DiagLine("view:", line);
            strncpy_s(s_viewTag, sizeof(s_viewTag), mode, _TRUNCATE);
            s_viewObj = self;
            s_viewSeat[0] = seat[0]; s_viewSeat[1] = seat[1]; s_viewSeat[2] = seat[2];
            s_viewHave = true;
        }
    }

    // The hook now runs for every camera class the game has, so the object
    // has to be checked before anything is written to it.
    if (!ScannerIsCameraObject(self, mode))
    {
        void* orig = OriginalForObject(self);
        AddHookObj(self, selfVt, orig, mode, 3);
        Slot60Fn call = orig ? (Slot60Fn)orig : g_orig60;
        return call ? call(self, dest) : nullptr;
    }

    void* orig = OriginalForObject(self);
    AddHookObj(self, selfVt, orig, mode, 2);
    return DriverComposeFast(self, dest, orig, mode);
}

// A camera vtable is a run of pointers into the game image. Validate hard
// before touching anything: on a different game build a wrong RVA would
// otherwise patch an unrelated vtable and corrupt the game.
static bool ValidateCameraVtable(BYTE* vt, uintptr_t imageSize, uintptr_t vtRva)
{
    if ((uintptr_t)vt & 7) return false;
    if (vtRva + 0x68 > imageSize) return false;   // candidate must be inside the image
    // ...and the memory must actually be committed and readable
    MEMORY_BASIC_INFORMATION vmbi{};
    if (!VirtualQuery(vt, &vmbi, sizeof(vmbi))) return false;
    if (vmbi.State != MEM_COMMIT) return false;
    if (vmbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    // the slots hold ABSOLUTE code pointers - they must point into the game
    // image, i.e. between the image base and base+size.
    const uintptr_t imageBase = (uintptr_t)GetModuleHandleW(NULL);
    const uintptr_t imageEnd = imageBase + imageSize;
    int codeSlots = 0;
    for (uint32_t k = 0; k < 0x68; k += 8)
    {
        uintptr_t v = *(uintptr_t*)(vt + k);
        if (v >= imageBase && v < imageEnd) codeSlots++;
    }
    if (codeSlots < 11) return false;

    // slot 0x60 must be a real code pointer we can call
    void* target = *(void**)(vt + 0x60);
    if (!target) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(target, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (!(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) return false;
    return true;
}

// A camera vtable is a run of pointers into the game image. Validate hard
// before touching anything: on a different game build a wrong RVA would
// otherwise patch an unrelated vtable and corrupt the game.

// Every camera class has its OWN compose function, so the original of each
// patched vtable has to be remembered separately - the hook has to call back
// into the right one.
struct VtableHook { uint64_t rva; void* orig; };
static VtableHook s_hooks[32];
static int        s_hookCount = 0;

// The original compose function of the vtable the object belongs to.
static void* OriginalForObject(void* obj)
{
    if (!obj) return nullptr;
    if (!MemReadable(obj, sizeof(void*))) return nullptr;
    void** vt = nullptr;
    memcpy(&vt, obj, sizeof(void*));
    if (!vt) return nullptr;
    HMODULE base = GetModuleHandleW(NULL);
    if (!base) return nullptr;
    for (int i = 0; i < s_hookCount; i++)
        if ((void*)((BYTE*)base + s_hooks[i].rva) == (void*)vt)
            return s_hooks[i].orig;
    return nullptr;
}

// patch the camera vtable's slot 0x60 with HookSlot60 (in-memory only)
static bool PatchVtableAt(uint64_t vtRva)
{
    HMODULE base = GetModuleHandleW(NULL);   // the game's own image
    if (!base) return false;
    BYTE* vt = (BYTE*)base + vtRva;

    DWORD oldProtect = 0;
    if (!VirtualProtect(vt, 0x60 + 8, PAGE_READWRITE, &oldProtect)) return false;

    void* cur = *(void**)(vt + 0x60);
    if (cur == (void*)&HookSlot60) { VirtualProtect(vt, 0x60 + 8, oldProtect, nullptr); return true; }  // already patched
    if (!cur) { VirtualProtect(vt, 0x60 + 8, oldProtect, nullptr); return false; }

    // remember the original so the hook can call the right one back
    bool known = false;
    for (int i = 0; i < s_hookCount; i++)
        if (s_hooks[i].rva == vtRva) { s_hooks[i].orig = cur; known = true; break; }
    if (!known && s_hookCount < (int)(sizeof(s_hooks) / sizeof(s_hooks[0])))
    {
        s_hooks[s_hookCount].rva = vtRva;
        s_hooks[s_hookCount].orig = cur;
        s_hookCount++;
    }
    if (!g_orig60) g_orig60 = (Slot60Fn)cur;
    *(void**)(vt + 0x60) = (void*)&HookSlot60;
    VirtualProtect(vt, 0x60 + 8, oldProtect, nullptr);
    return true;
}

// The chase compose slot 0x60 is a tiny known thunk:
//   40 53              push rbx
//   48 83 EC 20        sub  rsp,0x20
//   48 8B 89 <disp32>  mov  rcx,[rcx+0x76e0]
//   48 8B DA           mov  rbx,rdx
// Verifying these runtime bytes is what prevents patching an unrelated vtable
// (the earlier crash): the game decrypts .text in memory, so this is checked at
// runtime, never against the on-disk image.
static bool LooksLikeChaseThunk(uintptr_t p)
{
    if (!p) return false;
    unsigned char m[16] = {0};
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (void*)p, m, sizeof(m), &got) || got < sizeof(m))
        return false;
    static const unsigned char want[16] = {
        0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0x89,0,0,0,0,0x48,0x8B,0xDA
    };
    for (int i = 0; i < 16; i++)
    {
        if (i >= 9 && i <= 12) continue;   // <disp32> of [rcx+0x76e0]
        if (m[i] != want[i]) return false;
    }
    return true;
}

// ---- targeted hook on the chase CONFIG object's vtable slot 0x60 ----------
// The config object is the one whose +0x5cc/+0x5d8 fields we edit, and its
// slot 0x60 is a real (self, dest) compose-style method. Hook it with a naked
// forwarder: preserve every argument register (and xmm0-5), call our writer,
// restore, then tail-jump to the original. This works regardless of the exact
// signature and never redirects game code (only the vtable data entry).
// `self` (rcx) is the live config object being composed - write to IT, never to
// a cached s_cfgObj that may have been freed during a car load.
extern "C" void ChaseConfigWrite(void* self)
{
    OverlayChaseWriteConfig(self);
}

extern "C" void* g_configOrig = nullptr;

extern "C" __attribute__((naked)) void ChaseConfigHook()
{
    __asm__ __volatile__(
        // Save EVERY volatile GPR (incl. rax/r10/r11) - the original function
        // may use them as hidden arguments; clobbering one caused a late crash.
        "push %rcx\n\t"
        "push %rdx\n\t"
        "push %r8\n\t"
        "push %r9\n\t"
        "push %rax\n\t"
        "push %r10\n\t"
        "push %r11\n\t"
        "sub $0x80, %rsp\n\t"          // 0x00-0x1f shadow, 0x20-0x7f xmm
        "movups %xmm0, 0x20(%rsp)\n\t"
        "movups %xmm1, 0x30(%rsp)\n\t"
        "movups %xmm2, 0x40(%rsp)\n\t"
        "movups %xmm3, 0x50(%rsp)\n\t"
        "movups %xmm4, 0x60(%rsp)\n\t"
        "movups %xmm5, 0x70(%rsp)\n\t"
        "call ChaseConfigWrite\n\t"
        "movups 0x20(%rsp), %xmm0\n\t"
        "movups 0x30(%rsp), %xmm1\n\t"
        "movups 0x40(%rsp), %xmm2\n\t"
        "movups 0x50(%rsp), %xmm3\n\t"
        "movups 0x60(%rsp), %xmm4\n\t"
        "movups 0x70(%rsp), %xmm5\n\t"
        "add $0x80, %rsp\n\t"
        "pop %r11\n\t"
        "pop %r10\n\t"
        "pop %rax\n\t"
        "pop %r9\n\t"
        "pop %r8\n\t"
        "pop %rdx\n\t"
        "pop %rcx\n\t"
        "jmp *g_configOrig(%rip)\n\t"
    );
}

// Config vtables we have hooked (so we can restore them the moment the player
// leaves the car / enters the garage, where temporary preview camera configs
// are constructed and must not be touched).
static void* s_configVts[8] = { nullptr };
static int   s_configVtN = 0;

void ProxyUnhookConfigVtables()
{
    for (int i = 0; i < s_configVtN; i++)
    {
        void* vt = s_configVts[i];
        if (!vt) continue;
        if (*(void**)((BYTE*)vt + 0x60) != (void*)&ChaseConfigHook) continue;
        DWORD old = 0;
        if (!VirtualProtect(vt, 0x68, PAGE_READWRITE, &old)) continue;
        *(void**)((BYTE*)vt + 0x60) = g_configOrig;
        VirtualProtect(vt, 0x68, old, &old);
    }
    SLog("chase: CONFIG vtables unhooked (%d)\n", s_configVtN);
}

// Patch the config object's vtable slot 0x60 with the naked forwarder.
bool ProxyPatchConfigVtable(void* cfgObj)
{
    if (!cfgObj || !MemReadable(cfgObj, sizeof(void*))) return false;
    void* vt = nullptr;
    memcpy(&vt, cfgObj, sizeof(vt));
    if (!vt) return false;

    HMODULE base = GetModuleHandleW(nullptr);
    if (!base) return false;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)((BYTE*)base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const uintptr_t b = (uintptr_t)base;
    const uintptr_t e = b + nt->OptionalHeader.SizeOfImage;
    const uintptr_t rva = (uintptr_t)vt - b;
    if (rva + 0x68 > (e - b)) return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(vt, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;

    void* cur = *(void**)((BYTE*)vt + 0x60);
    if (!cur) return false;
    if (cur == (void*)&ChaseConfigHook) return true;   // already hooked

    MEMORY_BASIC_INFORMATION tbi{};
    if (!VirtualQuery(cur, &tbi, sizeof(tbi))) return false;
    if (tbi.State != MEM_COMMIT) return false;
    if (!(tbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) return false;

    // Both config vtables share the same slot-0x60 function; keep one original.
    if (!g_configOrig) g_configOrig = cur;
    else if (g_configOrig != cur)
    {
        SLog("chase: config vtable orig differs (%p vs %p) - skip\n", g_configOrig, cur);
        return false;
    }

    DWORD old = 0;
    if (!VirtualProtect(vt, 0x68, PAGE_READWRITE, &old)) return false;
    *(void**)((BYTE*)vt + 0x60) = (void*)&ChaseConfigHook;
    VirtualProtect(vt, 0x68, old, &old);
    bool known = false;
    for (int i = 0; i < s_configVtN; i++) if (s_configVts[i] == vt) { known = true; break; }
    if (!known && s_configVtN < (int)(sizeof(s_configVts) / sizeof(s_configVts[0])))
        s_configVts[s_configVtN++] = vt;
    SLog("chase: CONFIG vtable HOOKED vt=%p orig=%p\n", vt, cur);
    return true;
}

// Temporarily restore / re-install the driver-camera vtable hooks. During a
// car swap the game destroys and rebuilds camera objects; running our hook on
// those transient objects can corrupt the camera-collision cache (crash at a
// vector loop). Suspend the hooks while the swap happens.
void ProxySuspendCameraVtables()
{
    HMODULE base = GetModuleHandleW(nullptr);
    if (!base) return;
    for (int i = 0; i < s_hookCount; i++)
    {
        BYTE* vt = (BYTE*)base + s_hooks[i].rva;
        DWORD old = 0;
        if (!VirtualProtect(vt, 0x68, PAGE_READWRITE, &old)) continue;
        if (*(void**)(vt + 0x60) == (void*)&HookSlot60)
            *(void**)(vt + 0x60) = s_hooks[i].orig;
        VirtualProtect(vt, 0x68, old, &old);
    }
    SLog("vtable: driver hooks suspended\n");
}

void ProxyResumeCameraVtables()
{
    HMODULE base = GetModuleHandleW(nullptr);
    if (!base) return;
    for (int i = 0; i < s_hookCount; i++)
    {
        BYTE* vt = (BYTE*)base + s_hooks[i].rva;
        DWORD old = 0;
        if (!VirtualProtect(vt, 0x68, PAGE_READWRITE, &old)) continue;
        *(void**)(vt + 0x60) = (void*)&HookSlot60;
        VirtualProtect(vt, 0x68, old, &old);
    }
    SLog("vtable: driver hooks resumed\n");
}

// Patch the exact vtable of a live chase camera object (from cfg+0x48). This
// is a single validated vtable, not the old 15-vtable stage-3 sweep, and the
// object is recognised in the hook by this vtable identity (never the tag), so
// it cannot fall through into driver-camera code.
bool ProxyPatchChaseVtable(void* camObj)
{
    // The driver compose (g_orig60) must be known first: PatchVtableAt would
    // otherwise record the chase thunk as the generic fallback.
    if (!g_orig60) return false;
    if (!camObj || !MemReadable(camObj, sizeof(void*))) return false;
    void* vt = nullptr;
    memcpy(&vt, camObj, sizeof(vt));
    if (!vt) return false;
    if (IsChaseVtable(vt)) return true;   // already patched - cheap early out

    HMODULE base = GetModuleHandleW(nullptr);
    if (!base) return false;
    const uintptr_t imageSize = [] () -> uintptr_t {
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)GetModuleHandleW(nullptr);
        if (!dos) return 0;
        IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)((BYTE*)dos + dos->e_lfanew);
        return nt->OptionalHeader.SizeOfImage;
    }();
    if (!imageSize) return false;
    const uintptr_t rva = (uintptr_t)vt - (uintptr_t)base;
    if (rva + 0x68 > imageSize) return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(vt, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;

    void* target = *(void**)((BYTE*)vt + 0x60);
    if (!target) return false;
    MEMORY_BASIC_INFORMATION tbi{};
    if (!VirtualQuery(target, &tbi, sizeof(tbi))) return false;
    if (tbi.State != MEM_COMMIT) return false;
    if (!(tbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) return false;

    // Must look like a real camera vtable (same bar as ValidateCameraVtable).
    // This rejects fake "hit - 0x610" bases that are just the config object's
    // preceding bytes rather than an actual camera instance.
    int codeSlots = 0;
    for (uint32_t k = 0; k < 0x68; k += 8)
    {
        uintptr_t p = *(uintptr_t*)((BYTE*)vt + k);
        if (p >= (uintptr_t)base && p < (uintptr_t)base + imageSize) codeSlots++;
    }
    if (codeSlots < 11) return false;

    // Diagnostic: log the slot-0x60 bytes and the object's +0x610 class tag.
    // The caller only passes objects whose +0x610 tag was found in the heap
    // scan, i.e. real camera instances, so this is the compose object.
    {
        unsigned char tb[8] = {0}; SIZE_T tg = 0;
        ReadProcessMemory(GetCurrentProcess(), target, tb, sizeof(tb), &tg);
        char tag[16] = {0};
        if (MemReadable((BYTE*)camObj + 0x610, 15))
            memcpy(tag, (BYTE*)camObj + 0x610, 15);
        SLog("chase: vtable PATCH vt=%p slot60=%p bytes=%02x %02x %02x %02x tag='%s'\n",
             vt, target, tb[0], tb[1], tb[2], tb[3], tag);
    }

    // Publish the vtable BEFORE patching slot 0x60, so a compose that lands in
    // the tiny window is already recognised as a chase object.
    const int n = s_chaseVtCount.load(std::memory_order_acquire);
    if (n >= (int)(sizeof(s_chaseVts) / sizeof(s_chaseVts[0]))) return false;
    s_chaseVts[n].store((uintptr_t)vt, std::memory_order_relaxed);
    s_chaseVtCount.store(n + 1, std::memory_order_release);

    if (!PatchVtableAt(rva))
    {
        // roll the publication back
        s_chaseVtCount.store(n, std::memory_order_release);
        return false;
    }

    SLog("chase: vtable PATCHED vt=%p rva=0x%llx orig=%p\n",
         vt, (unsigned long long)rva, target);
    return true;
}

// Find chase-compose vtables directly in the runtime image: any vtable slot
// 0x60 that points at the known thunk. This does not depend on cfg+0x48, object
// tags, or heap layout, and the thunk signature guarantees the (self, dest)
// calling convention before we ever hook it. Runs once, after the image has
// been decrypted.
bool ProxyPatchChaseThunks()
{
    if (!g_orig60) return false;
    HMODULE base = GetModuleHandleW(nullptr);
    if (!base) return false;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)((BYTE*)base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const uintptr_t b = (uintptr_t)base;
    const uintptr_t e = b + nt->OptionalHeader.SizeOfImage;
    int found = 0;

    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD si = 0; si < nt->FileHeader.NumberOfSections; si++, sec++)
    {
        char nm[9] = {0};
        memcpy(nm, sec->Name, 8);
        if (strcmp(nm, ".rdata") != 0 && strcmp(nm, ".data") != 0) continue;

        uintptr_t s = b + sec->VirtualAddress;
        uintptr_t end = s + sec->Misc.VirtualSize;
        if (end > e) end = e;

        for (uintptr_t q = s; q + 8 <= end; q += 8)
        {
            uintptr_t v = *(uintptr_t*)q;
            if (v < b || v + 16 > e) continue;
            if (!LooksLikeChaseThunk(v)) continue;

            uintptr_t vt = q - 0x60;                 // slot 0x60 is the compose
            if (vt < b || vt + 0x68 > e || (vt & 7)) continue;

            // Plausible vtable: several slots must point into the image.
            int codeSlots = 0;
            for (uint32_t k = 0; k < 0x68; k += 8)
            {
                uintptr_t p = *(uintptr_t*)(vt + k);
                if (p >= b && p < e) codeSlots++;
            }
            if (codeSlots < 6) continue;
            if (IsChaseVtable((void*)vt)) continue;

            const int n = s_chaseVtCount.load(std::memory_order_acquire);
            if (n >= (int)(sizeof(s_chaseVts) / sizeof(s_chaseVts[0]))) break;
            s_chaseVts[n].store((uintptr_t)vt, std::memory_order_relaxed);
            s_chaseVtCount.store(n + 1, std::memory_order_release);

            if (PatchVtableAt((uint64_t)(vt - b)))
            {
                found++;
                SLog("chase: THUNK vtable patched vt=%p thunk=%p\n", (void*)vt, (void*)v);
            }
            else
            {
                s_chaseVtCount.store(n, std::memory_order_release);
            }
        }
    }
    if (found) SLog("chase: thunk scan patched %d vtable(s)\n", found);
    return found > 0;
}

// Candidate vtables found by discovery, tried one at a time.
static uint32_t s_candidates[96];
static int s_candidateCount = 0;
static int s_candidateIndex = 0;
static bool s_candidatesLoaded = false;

static void PatchVtable()
{
    static int s_reported = 0;
    HMODULE base = GetModuleHandleW(NULL);
    if (!base) return;
    uintptr_t imageSize = 0;
    {
        IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
        IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)((BYTE*)base + dos->e_lfanew);
        imageSize = nt->OptionalHeader.SizeOfImage;
    }

    // 1) fast path: the known vtable for this game build
    if (!g_orig60 && ValidateCameraVtable((BYTE*)base + kVtableRva, imageSize, kVtableRva))
    {
        if (PatchVtableAt(kVtableRva))
            DiagU64("vtable: known RVA validated and patched:", kVtableRva);
    }
    else if (!g_orig60 && s_reported == 0)
    {
        DiagU64("vtable: known RVA did not validate on this build", kVtableRva);
    }

    // 2) Validated discovery. The hook now guards every object before touching
    //    anything (ScannerIsCameraObject + early return for non-cameras/chase),
    //    so the sibling camera-family vtables are safe to patch. This is what
    //    makes Hood / BumperHigh cameras editable - they use sibling vtables,
    //    not the single known Driver vtable. Each candidate is still validated
    //    as a real camera vtable before patching.
    if (!s_candidatesLoaded)
    {
        static int s_discAttempts = 0;
        s_candidateCount = DiscoverCameraVtables(s_candidates,
            (int)(sizeof(s_candidates) / sizeof(s_candidates[0])),
            (uint32_t)kVtableRva);
        s_discAttempts++;
        // The real camera family is ~7 vtables. A much larger count means the
        // image was only partially decrypted (the signature matched a generic
        // function) or the build changed. Patching dozens of vtables is how a
        // startup can hang/crash, so treat >32 as a failed discovery and keep
        // retrying the validated known RVA instead.
        if (s_candidateCount > 0 && s_candidateCount <= 32)
        {
            s_candidatesLoaded = true;
            DiagU64("vtable: discovery found camera vtables:", (unsigned long long)s_candidateCount);
        }
        else if (s_candidateCount > 32)
        {
            if (s_discAttempts == 1 || (s_discAttempts % 20) == 0)
                DiagU64("vtable: discovery suspicious, not patching:", (unsigned long long)s_candidateCount);
            s_candidateCount = 0;   // do not patch an over-broad family
        }
        else if (s_discAttempts == 1 || (s_discAttempts % 20) == 0)
        {
            DiagU64("vtable: discovery found 0 (retrying):", (unsigned long long)s_discAttempts);
        }
    }
    for (int i = 0; i < s_candidateCount; i++)
    {
        const uint32_t vtRva = s_candidates[i];
        if (vtRva == kVtableRva) continue;                 // already patched above
        if (!ValidateCameraVtable((BYTE*)base + vtRva, imageSize, vtRva))
        {
            DiagU64("vtable: candidate failed validation, skipped:", vtRva);
            continue;
        }
        if (PatchVtableAt(vtRva))
            DiagU64("vtable: sibling patched:", vtRva);
    }
}

// ---------------------------------------------------------------------------
// Self-install: the Windows loader only requests the name the game's import
// table contains (dxgi.dll). A file called FH6CamTool.dll therefore has to
// also exist under that name. Instead of asking the user to rename/copy, the
// DLL creates a HARD LINK next to itself: both names remain the SAME physical
// file, so there is still exactly one DLL to update and distribute.
//
// This is deliberately done with CreateHardLinkW (no admin, no second copy).
// On a volume without hard-link support (exFAT) it falls back to a copy.
// ---------------------------------------------------------------------------
static bool GetSelfPathW(wchar_t* out, DWORD cap)
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&GetSelfPathW, &self))
        return false;
    DWORD n = GetModuleFileNameW(self, out, cap);
    return n > 0 && n < cap;
}

static bool SameFileW(const wchar_t* a, const wchar_t* b)
{
    HANDLE ha = CreateFileW(a, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (ha == INVALID_HANDLE_VALUE) return false;
    HANDLE hb = CreateFileW(b, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (hb == INVALID_HANDLE_VALUE) { CloseHandle(ha); return false; }
    BY_HANDLE_FILE_INFORMATION ia{}, ib{};
    bool same = GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib) &&
                ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                ia.nFileIndexHigh == ib.nFileIndexHigh &&
                ia.nFileIndexLow  == ib.nFileIndexLow;
    CloseHandle(ha);
    CloseHandle(hb);
    return same;
}

static void InstallLog(const wchar_t* text)
{
    wchar_t self[MAX_PATH];
    if (!GetSelfPathW(self, MAX_PATH)) return;
    wchar_t* slash = wcsrchr(self, L'\\');
    if (!slash) return;
    *slash = 0;
    wchar_t path[MAX_PATH];
    _snwprintf(path, MAX_PATH - 1, L"%s\\fh6camtool_install.log", self);
    path[MAX_PATH - 1] = 0;
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    char buf[1024];
    int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, buf, (int)sizeof(buf) - 1,
                                nullptr, nullptr);
    if (n > 0)
    {
        DWORD wrote = 0;
        WriteFile(h, buf, (DWORD)(n - 1), &wrote, nullptr);
        WriteFile(h, "\r\n", 2, &wrote, nullptr);
    }
    CloseHandle(h);
}

// Returns 0 on success (target now resolves to this file), 1..5 on failure.
// onlyIfMissing: used by the running game itself - never replace a foreign
// dxgi.dll (another mod), just create the friendly name if it is absent.
static int EnsureProxyLink(bool onlyIfMissing, bool showMessage)
{
    // Silent/scripted installs (and the automated test) can suppress the UI.
    wchar_t silent[8] = {0};
    if (GetEnvironmentVariableW(L"FH6CAMTOOL_SILENT", silent, 8) > 0)
        showMessage = false;

    wchar_t self[MAX_PATH];
    if (!GetSelfPathW(self, MAX_PATH))
    {
        if (showMessage)
            MessageBoxW(nullptr, L"FH6 Cam Tool: cannot determine its own path.",
                        L"FH6 Cam Tool", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        return 1;
    }

    wchar_t dir[MAX_PATH];
    wcscpy(dir, self);
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (!slash) return 2;
    *slash = 0;

    // The interactive installer is easy to run from the wrong folder (e.g.
    // straight out of Downloads). Refuse unless the game exe is next to us.
    if (showMessage)
    {
        wchar_t gameExe[MAX_PATH];
        _snwprintf(gameExe, MAX_PATH - 1, L"%s\\forzahorizon6.exe", dir);
        gameExe[MAX_PATH - 1] = 0;
        if (GetFileAttributesW(gameExe) == INVALID_FILE_ATTRIBUTES)
        {
            MessageBoxW(nullptr,
                L"Put FH6CamTool.dll in the Forza Horizon 6 folder\n"
                L"(the folder that contains forzahorizon6.exe), then run the installer again.",
                L"FH6 Cam Tool", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
            return 5;
        }
    }

    const wchar_t* selfName = wcsrchr(self, L'\\');
    selfName = selfName ? selfName + 1 : self;
    const bool selfIsDxgi = (_wcsicmp(selfName, L"dxgi.dll") == 0);

    wchar_t target[MAX_PATH];
    _snwprintf(target, MAX_PATH - 1, L"%s\\%s", dir,
               selfIsDxgi ? L"FH6CamTool.dll" : L"dxgi.dll");
    target[MAX_PATH - 1] = 0;

    if (SameFileW(target, self))
        return 0;                                   // already linked

    const bool targetExists = GetFileAttributesW(target) != INVALID_FILE_ATTRIBUTES;
    if (targetExists)
    {
        // When we are the game-loaded dxgi.dll, the other name is OUR friendly
        // alias: replace a stale copy so it matches this build. When we are the
        // friendly name (injected), never replace a foreign dxgi.dll.
        if (onlyIfMissing && !selfIsDxgi) return 0;
        wchar_t backup[MAX_PATH];
        _snwprintf(backup, MAX_PATH - 1, L"%s.fh6camtool-backup", target);
        backup[MAX_PATH - 1] = 0;
        DeleteFileW(backup);
        if (!MoveFileExW(target, backup, MOVEFILE_REPLACE_EXISTING))
        {
            if (showMessage)
            {
                wchar_t msg[900];
                _snwprintf(msg, 899,
                    L"FH6 Cam Tool could not move the existing file aside:\n\n%s\n\n"
                    L"Close any mod/overlay that owns it and try again.", target);
                msg[899] = 0;
                MessageBoxW(nullptr, msg, L"FH6 Cam Tool",
                            MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
            }
            InstallLog(L"FAIL: could not back up existing target");
            return 3;
        }
        InstallLog(L"existing target backed up to *.fh6camtool-backup");
    }

    bool linked = CreateHardLinkW(target, self, nullptr) != 0;
    if (!linked)
    {
        // exFAT / FAT32 / a locked-down volume: a copy still works, it just
        // has to be refreshed when the tool is updated.
        linked = CopyFileW(self, target, FALSE) != 0;
        InstallLog(linked ? L"hard link unsupported - copied instead"
                          : L"FAIL: hard link and copy both failed");
    }
    else
    {
        InstallLog(L"hard link created");
    }

    if (!linked)
    {
        if (showMessage)
        {
            wchar_t msg[900];
            _snwprintf(msg, 899,
                L"FH6 Cam Tool could not create:\n\n%s\n\n"
                L"Run the installer from the game folder with write permission.",
                target);
            msg[899] = 0;
            MessageBoxW(nullptr, msg, L"FH6 Cam Tool",
                        MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        }
        return 4;
    }

    if (showMessage)
    {
        wchar_t msg[900];
        _snwprintf(msg, 899,
            L"FH6 Cam Tool is installed.\n\n"
            L"%s\n\n"
            L"Both names are the same file. Launch the game from Steam.",
            target);
        msg[899] = 0;
        MessageBoxW(nullptr, msg, L"FH6 Cam Tool",
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    }
    return 0;
}

// rundll32 entry points. Usage (one time, from the game folder):
//   rundll32.exe FH6CamTool.dll,FH6CamToolInstall
extern "C" __declspec(dllexport) void CALLBACK FH6CamToolInstall(HWND, HINSTANCE, LPSTR, int)
{
    EnsureProxyLink(false, true);
}
extern "C" __declspec(dllexport) void CALLBACK FH6CamToolInstallQuiet(HWND, HINSTANCE, LPSTR, int)
{
    EnsureProxyLink(false, false);
}
extern "C" __declspec(dllexport) void CALLBACK FH6CamToolUninstall(HWND, HINSTANCE, LPSTR, int)
{
    wchar_t self[MAX_PATH];
    if (!GetSelfPathW(self, MAX_PATH)) return;
    wchar_t dir[MAX_PATH];
    wcscpy(dir, self);
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (!slash) return;
    *slash = 0;
    const wchar_t* selfName = wcsrchr(self, L'\\');
    selfName = selfName ? selfName + 1 : self;
    const bool selfIsDxgi = (_wcsicmp(selfName, L"dxgi.dll") == 0);
    wchar_t other[MAX_PATH];
    _snwprintf(other, MAX_PATH - 1, L"%s\\%s", dir,
               selfIsDxgi ? L"FH6CamTool.dll" : L"dxgi.dll");
    other[MAX_PATH - 1] = 0;
    if (SameFileW(other, self))
    {
        DeleteFileW(other);
        InstallLog(selfIsDxgi ? L"removed FH6CamTool.dll link"
                              : L"removed dxgi.dll link");
    }
    wchar_t backup[MAX_PATH];
    _snwprintf(backup, MAX_PATH - 1, L"%s.fh6camtool-backup", other);
    backup[MAX_PATH - 1] = 0;
    if (GetFileAttributesW(backup) != INVALID_FILE_ATTRIBUTES)
        MoveFileExW(backup, other, MOVEFILE_REPLACE_EXISTING);
    MessageBoxW(nullptr,
        L"FH6 Cam Tool link removed.\n\n"
        L"The FH6CamTool.dll file itself was not deleted.",
        L"FH6 Cam Tool", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
}

// Wait for the game's own visible main window. Creating a topmost layered
// window (or starting the scanner threads) before the game has its window up
// races the game's startup and can leave it spinning before the splash on
// some PCs. Everything the tool does is therefore deferred until the game's
// window exists.
struct GameWindowCtx { DWORD pid; HWND hwnd; };
static BOOL CALLBACK FindGameWindowProc(HWND h, LPARAM l)
{
    GameWindowCtx* c = (GameWindowCtx*)l;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid) return TRUE;
    if (!IsWindowVisible(h)) return TRUE;
    RECT rc{};
    if (!GetWindowRect(h, &rc)) return TRUE;
    if (rc.right - rc.left < 200 || rc.bottom - rc.top < 200) return TRUE;
    c->hwnd = h;
    return FALSE;
}
static HWND FindGameWindow()
{
    GameWindowCtx c{ GetCurrentProcessId(), nullptr };
    EnumWindows(FindGameWindowProc, (LPARAM)&c);
    return c.hwnd;
}
static HWND WaitForGameWindow(DWORD timeoutMs)
{
    DWORD start = GetTickCount();
    for (;;)
    {
        HWND h = FindGameWindow();
        if (h) return h;
        if (GetTickCount() - start >= timeoutMs) return nullptr;
        Sleep(100);
    }
}

static DWORD WINAPI WorkerThread(LPVOID)
{
    // Open the startup log IMMEDIATELY. If the game crashes during early
    // startup this file is the only evidence, so the window where a crash
    // leaves no log at all has to be as small as possible.
    DiagOpen();

    // Let the loader finish initializing before touching game memory.
    Sleep(300);

    // Do NOT patch ntdll this early. Installing the file hook during the
    // game's splash/loading writes to ntdll!NtCreateFile/NtOpenFile while the
    // game is actively opening files; on some PCs that race leaves the main
    // thread stuck before the splash screen. The scanner installs the same
    // hook at the first in-car camera (game fully up), which is early enough
    // for car swaps and cannot race the startup load.

    // Single-file build: do NOT create a second name. The game folder keeps
    // exactly one tool file, dxgi.dll. (The advanced install exports below are
    // never called by the game.)
    {
        wchar_t exePath[MAX_PATH] = {0};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        DiagLine("=== FH6 Cam Tool loaded ===", "");
        DiagLineW("game exe :", exePath);
        wchar_t self[MAX_PATH] = {0};
        HMODULE selfMod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)&WorkerThread, &selfMod))
            GetModuleFileNameW(selfMod, self, MAX_PATH);
        DiagLineW("module   :", self);
        // the game build this DLL is running against - the single most useful
        // line when a user reports "it does not work for me"
        DWORD vms = 0, vls = 0;
        {
            DWORD handle = 0;
            DWORD sz = GetFileVersionInfoSizeW(exePath, &handle);
            if (sz)
            {
                std::vector<BYTE> buf(sz);
                if (GetFileVersionInfoW(exePath, handle, sz, buf.data()))
                {
                    VS_FIXEDFILEINFO* fi = nullptr; UINT flen = 0;
                    if (VerQueryValueW(buf.data(), L"\\", (LPVOID*)&fi, &flen) && fi)
                    {
                        vms = fi->dwFileVersionMS;
                        vls = fi->dwFileVersionLS;
                    }
                }
            }
        }
        DiagVersion("version  :", vms, vls);
    }

    // Wait for the game's own window before doing ANYTHING else. Patching the
    // camera vtable and starting the overlay/scanner while the game is still
    // initializing races its startup and can leave it spinning before the
    // splash on some PCs. Once the window exists the image is fully
    // decrypted, so discovery is reliable too.
    // NOTE: the vtable patch must stay EARLY. It was tried after the game
    // window appeared (with a settle delay) and the game consistently exited
    // at the splash; patching at ~1 s is what the working builds do.
    DiagLine("startup: patching early", "");

    // Patch only the validated known RVA (safe path); universal discovery is
    // disabled inside PatchVtable because patching non-camera vtables crashes.
    for (int i = 0; i < 400; i++)
    {
        Sleep(50);
        PatchVtable();
        // Keep retrying sibling discovery for a few seconds: it runs against
        // the decrypting image and can transiently find 0. Break once found,
        // or after ~5 s regardless - otherwise the overlay (started below)
        // would be delayed up to 20 s on a build where discovery fails.
        if ((g_orig60 && s_candidatesLoaded) || i > 100) break;
    }
    if (!g_orig60)
        DiagLine("vtable: discovery failed after ~5s - overlay will still start, driver cams may not be editable on this build", "");

    // No lerp instrumentation: code patches and DR breakpoints on game
    // threads are detected and the process is killed (proven 2026-12-11:
    // bare-jmp trampoline, 16-byte patch, and touch-nothing DR handler all
    // died silently within seconds; DR on our own thread survived).


    // The overlay must not depend on any camera composing first - in a chase
    // view no driver camera ever composes, so the panel would never appear.
    // The hook path starts the overlay on the first driver compose; this call
    // covers chase/menu views. Guarded by the same atomic - otherwise BOTH
    // paths would create a second panel (and a second scanner worker), which
    // is exactly what made HIDE look broken (it hid one of the two).
    DiagLine("startup: vtable stage done - overlay starting in 2s", "");
    Sleep(2000);
    if (!g_bootstrapped.exchange(true))
        BootstrapUi();
    DiagLine("startup: overlay thread launched", "");
    return 0;
}

// ---- DXGI exports the game imports (forwarded to the real System32 DXGI) ----
// Resolve the real dxgi.dll through the loader's System32-only search. The old
// hard-coded C:\Windows path broke on any PC whose Windows drive is not C:.
static HMODULE RealDXGI()
{
    static HMODULE h = nullptr;
    if (h) return h;

    // ALWAYS load by FULL PATH into System32. Do NOT use
    // LoadLibraryExW(L"dxgi.dll", LOAD_LIBRARY_SEARCH_SYSTEM32): when a module
    // with the same base name is already loaded (this proxy!), the loader
    // returns THAT module, so GetProcAddress would hand us our own exports and
    // CreateDXGIFactory* would call itself forever (game spins before splash).
    wchar_t sys[MAX_PATH] = {0};
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n && n + 10 < MAX_PATH)
    {
        wcscat(sys, L"\\dxgi.dll");
        h = LoadLibraryExW(sys, nullptr, 0);
    }
    if (!h)
        return h;

    // Safety net: never return ourselves, whatever the loader did.
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)&RealDXGI, &self) && self == h)
    {
        FreeLibrary(h);
        h = nullptr;
    }
    return h;
}

typedef HRESULT (WINAPI *CreateDXGIFactory1Fn)(REFIID, void**);
typedef HRESULT (WINAPI *CreateDXGIFactoryFn)(REFIID, void**);
typedef HRESULT (WINAPI *CreateDXGIFactory2Fn)(UINT, REFIID, void**);

extern "C" __declspec(dllexport) HRESULT WINAPI CreateDXGIFactory(REFIID riid, void** ppFactory)
{
    CreateDXGIFactoryFn real = (CreateDXGIFactoryFn)(void*)GetProcAddress(RealDXGI(), "CreateDXGIFactory");
    return real ? real(riid, ppFactory) : E_FAIL;
}

extern "C" __declspec(dllexport) HRESULT WINAPI CreateDXGIFactory1(REFIID riid, void** ppFactory)
{
    CreateDXGIFactory1Fn real = (CreateDXGIFactory1Fn)(void*)GetProcAddress(RealDXGI(), "CreateDXGIFactory1");
    return real ? real(riid, ppFactory) : E_FAIL;
}

extern "C" __declspec(dllexport) HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID riid, void** ppFactory)
{
    CreateDXGIFactory2Fn real = (CreateDXGIFactory2Fn)(void*)GetProcAddress(RealDXGI(), "CreateDXGIFactory2");
    return real ? real(flags, riid, ppFactory) : E_FAIL;
}


// AppInit_DLLs loads this module into EVERY process that links user32. It must
// be completely inert everywhere except the game. Check the host executable's
// file name (universal - no hard-coded paths/drives) using only loader-safe
// APIs, and start the worker only for Forza Horizon 6.
static bool IsGameProcess()
{
    wchar_t exe[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    // find the last path separator
    const wchar_t* name = exe;
    for (const wchar_t* p = exe; *p; ++p)
        if (*p == L'\\' || *p == L'/') name = p + 1;
    // case-insensitive ASCII compare against forzahorizon6.exe
    const wchar_t* target = L"forzahorizon6.exe";
    size_t i = 0;
    for (; name[i] && target[i]; ++i)
    {
        wchar_t c = name[i];
        if (c >= L'A' && c <= L'Z') c = c - L'A' + L'a';
        if (c != target[i]) return false;
    }
    return name[i] == 0 && target[i] == 0;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hinst);
        // DllMain runs during process init - keep it to loader-safe API calls
        // only: no file I/O, no CRT, no code patching. Under AppInit_DLLs this
        // module is present in all processes, so bail out unless it is the game.
        if (!IsGameProcess()) return TRUE;
        // The worker thread does everything after the loader has finished.
        CreateThread(nullptr, 0,WorkerThread, nullptr, 0, nullptr);
    }
    return TRUE;
}


