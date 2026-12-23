// FH6 Cam Tool - in-process overlay for Forza Horizon 6.
//
// Runs INSIDE the game process, hosted by the dxgi.dll proxy loaded from the
// game folder (no existing game files are modified):
//   - the proxy forwards the game's DXGI factory imports to the real
//     System32 dxgi.dll, patches the cockpit camera's vtable slot 0x60 with
//     a hook that rotates the camera's look axis (camera-only tilt), and
//     starts this panel thread on the first camera compose
//   - a normal Win32 window, borderless + semi-transparent + always-on-top -
//     clicks land on the panel while keyboard/focus stay in the game
//   - the sliders write the game's camera offsets directly (no RPM, no scan)
//   - never activates itself, so the game never pauses and never loses input
//
// Keys / behavior:
//   - INSERT or F2 toggles the overlay on/off (polled, edge-triggered)
//   - follows the game window (top-right corner); the game runs fullscreen
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <cstdarg>
#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include <intrin.h>

#include "scanner.h"
#include "zipex.h"

// forward declarations (defined next to the offset memory, further down)
static void RecordToolBake(const char* car, const char* cam, float x, float y, float z);
static void ForgetToolBake(const char* car, const char* cam);
static void SaveAllBakes();
static bool LookupLastBake(const char* car, const char* cam, float* bx, float* by, float* bz);
static bool ReadLocatorPos(const std::string& xml, const char* locator, float out[3]);
static bool SaveChaseValues();
static bool LoadChaseValues();
static void ChasePrimeChaseTableFromSaved(const char* car);

static HWND             g_gameHwnd = nullptr;
static HWND             g_panel = nullptr;
static float            g_offX = 0.0f, g_offY = 0.0f, g_offZ = 0.0f, g_offT = 0.0f;
static uint32_t         g_seenCarGen = 0;          // last car generation the panel handled
static uint32_t         g_seenModeGen = 0;         // last camera generation the panel handled
static bool             g_wasEditable = true;      // last known camera-editability

// ReadFileText / WriteFileText / GameFolderPath are defined further down; the
// chase helpers (and the early axis dispatchers) need them declared first.
static std::string ReadFileText(const char* path, bool* ok);
static bool        WriteFileText(const char* path, const std::string& data);
static std::string GameFolderPath();

// --- chase camera mode -------------------------------------------------------
// The chase (FollowCam) classes do NOT share the FHCamera-family compose fn,
// so the in-memory hook never sees them and cannot write their offsets. What
// the game does honour is the game-folder file mediapc\Camera\CameraSettings.ini,
// which stores the chase values (RadiusOffsetGlobal / HeightOffsetGlobal /
// TargetYOffsetGlobal / FOV) per class. The chase mode below edits exactly
// those keys and writes the file; the values apply after a relaunch.
enum PanelMode { MODE_DRIVER = 0, MODE_CHASE_LOW = 1, MODE_CHASE_HIGH = 2 };
static int     g_mode = MODE_DRIVER;

struct ChaseVals
{
    float rad, hgt, tgt, fov;
};

// Default fallback values (from the shipped game image). These are ONLY used
// if the mediapc CameraSettings.ini has no value - the REAL stock at runtime
// is whatever the game has in that INI, which varies per build/car. The tool
// copies the INI values into kChaseStock at startup so slider deltas begin at
// zero and ZERO/RESET restore the game's actual stock, not a stale constant.
static ChaseVals kChaseStock[2] = {
    { -0.350000f, 0.698800f, 0.576351f, 55.0f },  // FollowLowCam fallback
    { -0.300000f, -1.675100f, -1.804000f, 60.0f } // FollowHighCam fallback
};
static const char* kChaseSection[2] = { "FollowLowCam", "FollowHighCam" };
static ChaseVals        g_chaseVals[2] = { kChaseStock[0], kChaseStock[1] };
// T axis in chase mode is a camera tilt (degrees), independent of the game's
// FOV (which a separate mod owns). One value per chase variant, tool-side.
static float            g_chaseTilt[2] = { 0.0f, 0.0f };
uintptr_t               g_chaseVtable[2] = { 0, 0 };   // discovered at runtime
uintptr_t               g_chaseCfgObj[2] = { 0, 0 };   // exact objects, for hook guard

// Live chase T: the follow camera's vertical look is a cached float at
// config+0x5d8. Writing it tilts the view immediately and the value persists,
// so no compose hook is needed (the game terminates on code redirection).
// Live chase camera fields (verified by reversible single-field probes):
//   +0x5cc height / 10     (0.0695)     <- Z slider (height, x0.1) + Y (vertical move)
//   +0x5d4 radius offset (-0.35)        <- X slider (forward/back, direct)
//   +0x5d8 target-Y / 10   (0.06988)    <- T slider (tilt, x0.25) + Y (vertical move)
//   Y slider -> direct up/down: moves +0x5cc and +0x5d8 together by the same
//   amount, so the whole rig translates vertically. (X and Y functions swapped.)
static const uintptr_t  kChaseFldX = 0x5e4;
static const uintptr_t  kChaseFldY = 0x5cc;
static const uintptr_t  kChaseFldZ = 0x5d4;
static const uintptr_t  kChaseFldT = 0x5d8;
static const float      kChaseTiltScale = 0.25f;
// Per-car stock: captured from the LIVE camera fields the moment a car is
// detected, before any of our writes. The config-block tgt does NOT map to
// +0x5d8 as tgt/10 (it changes per car/session unpredictably), so deriving the
// baseline from it corrupts the camera. A clean live capture is the only truth.
static float            s_stockY[2]={0,0}, s_stockZ[2]={0,0}, s_stockT[2]={0,0};
static bool             g_chaseStockFromIni = false;  // kChaseStock came from CameraSettings.ini
static bool             s_chaseReady[2] = { false, false };
static bool             s_baselineValid[2] = { false, false };  // gate writes until captured
static bool             s_edited[2] = { false, false };         // variant has a non-zero slider delta
static float            s_wantY[2]={-1e30f,-1e30f},
                        s_wantZ[2]={-1e30f,-1e30f}, s_wantT[2]={-1e30f,-1e30f};
// DELTA HOLD. The game keeps writing its own (spring/rest) values into the
// chase fields, so an absolute held value always fights it and a wrong
// baseline shifts the camera. Instead we hold an OFFSET on top of the last
// value the GAME itself wrote: base is re-read whenever the field differs
// from our last write.
static float            s_deltaY[2]={0,0}, s_deltaZ[2]={0,0}, s_deltaT[2]={0,0};
static float            s_baseY[2]={0,0}, s_baseT[2]={0,0}, s_baseZ[2]={0,0};
static float            s_lastWY[2]={0,0}, s_lastWT[2]={0,0}, s_lastWZ[2]={0,0};
static bool             s_baseValidW[2][3]={};  // adopted base valid per field [variant][Y,Z,T] (compose writer only)
// Car-change tracking: while a new camera car id is pending confirmation,
// suspend edits so the writer cannot overwrite the new car's live rest with
// the outgoing car's base+delta. On confirmation the active variant's base is
// re-anchored to that live rest (config-derived stock is NOT the live rest:
// measured Low config 0.06988/-0.35/0.06988 vs live 0.08648/-0.15/-0.30352).
static volatile bool    s_carChangePending = false;
static volatile bool    s_rebaseLive[2] = { false, false };
// Per-car camera base table (in the game's heap): [0..3] = Low base
// (Y,Z,T,0), [0x10..0x1F] = High base (Y,Z,T,0). The game reads these when
// it activates a chase camera, so writing the edited absolute values here
// makes its own first frame already edited (no post-activation jump). Found
// once per car by scanning writable private memory for the captured stock
// triplet; see ChaseScanForBaseTable.
static uintptr_t        s_baseTable = 0;
// Which car the patched chase entries in s_baseTable belong to. The game
// reuses the same allocation across car swaps and updates only the driver
// slots, so chase slots can still hold the PREVIOUS car's patched rest values.
static char             s_baseTableOwnerCar[64] = {0};
static float            s_tableStockY[2] = {0,0}, s_tableStockZ[2] = {0,0}, s_tableStockT[2] = {0,0};
static float            s_tableLastY[2] = {0,0}, s_tableLastZ[2] = {0,0}, s_tableLastT[2] = {0,0};
static bool             s_tableStockKnown[2] = {false,false};
// True once a variant's table slot has held a real (nonzero) base for this
// car. Lets ChaseSyncBaseTable accept an untouched all-zero slot at discovery
// while still treating a later zeroing (car swap clearing the table) as a
// content change.
static bool             s_tableHadValue[2] = {false,false};
static volatile LONG    s_tableScanReq = 0;
static volatile LONG    s_tableGen = 0;
static DWORD            s_tableSyncAt = 0;
// Driver-mode table-scan request (filled by scanner.cpp via the exported
// function below, consumed by the background table scanner).
static volatile LONG    s_drvScanReq = 0;
static volatile LONG    s_drvScanSlot = -1;
static float            s_drvScanX = 0.0f, s_drvScanY = 0.0f, s_drvScanZ = 0.0f;
static char             s_pendingCar[64] = {0};
static DWORD            s_pendingSince = 0;
static char             s_lastCarFromCam[64] = {0};
// The per-car base table can be found from a driver-camera compose before the
// first chase activation. In that case we also preload the car's saved chase
// values and patch the Low/High entries right away, so the first chase switch
// already loads the edited position (no stock->edited landing).
static bool             s_tablePrimedChase = false;
static char             s_tablePrimedCar[64] = {0};
void OverlayRequestDriverBaseTableScan(int slotFloatIndex, float x, float y, float z)
{
    s_drvScanSlot = slotFloatIndex;
    s_drvScanX = x; s_drvScanY = y; s_drvScanZ = z;
    InterlockedExchange(&s_drvScanReq, 1);
}
// All temporary probe/sampling diagnostics were removed: the field values
// are correct per variant; the trust issue was that we WROTE config-derived
// numbers over the game's own per-car rest even at zero sliders.
// NOTE: variant-switch glide experiments (corridor seeding, unconditional
// spring-follow, init adoption) were reverted after measurement: with
// writes suppressed, the cfg fields change ONCE at activation (init
// burst) and then sit static - the transit lives in the game's internal
// pose/transition system, whose snapshot is not reachable from the
// fields (same infeasibility as the driver-view switch flash). Seeding
// from the live field therefore only adopts burst transients (measured:
// T stuck at 0.28423 vs target 0.06144, Z garbage 311208.9 adopted).
// Activation seeding is snap-to-stock below; edited-arrival snap is the
// internal transition landing, inherent like the driver flash.
// No timed write suspensions anywhere in the chase path: writes are gated
// by validity events (config object discovered+validated, baseline captured
// for this car, wants armed), never by timers, so edits land on the very
// next compose.
static void ChaseCaptureBaseline(int s);   // defined below
static bool ChaseBaselineFromConfig(int s); // defined below

float OverlayChaseTiltRadians(int variant)
{
    if (variant < 0 || variant > 1) return 0.0f;
    const float kDeg2Rad = 3.14159265358979323846f / 180.0f;
    return g_chaseTilt[variant] * kDeg2Rad;
}


static std::string ChaseSectionKey(int sec, const char* key)
{
    std::string k = kChaseSection[sec];
    k += '\\';
    k += key;
    return k;
}

static std::string ChaseSettingsPath()
{
    const std::string dir = GameFolderPath();
    if (dir.empty()) return std::string();
    return dir + "\\mediapc\\Camera\\CameraSettings.ini";
}

// Read the four axis values for one chase section from the mediapc override.
// Missing keys fall back to the shipped values. Returns false if the file is
// missing or unreadable.
static bool LoadChaseFromIni()
{
    const std::string path = ChaseSettingsPath();
    if (path.empty()) return false;
    bool ok = false;
    const std::string ini = ReadFileText(path.c_str(), &ok);
    if (!ok) return false;

    for (int sec = 0; sec < 2; sec++)
    {
        struct { const char* key; float* slot; } entries[4] = {
            { "RadiusOffsetGlobal",  &g_chaseVals[sec].rad },
            { "HeightOffsetGlobal",  &g_chaseVals[sec].hgt },
            { "TargetYOffsetGlobal", &g_chaseVals[sec].tgt },
            { "FOV",                 &g_chaseVals[sec].fov },
        };
        for (int e = 0; e < 4; e++)
        {
            std::string needle = ChaseSectionKey(sec, entries[e].key);
            needle += ' ';
            size_t p = ini.find(needle);
            if (p == std::string::npos) continue;
            size_t v = p + needle.size();
            size_t eol = ini.find_first_of("\r\n", v);
            double val = atof(ini.substr(v, eol == std::string::npos ? std::string::npos : eol - v).c_str());
            *entries[e].slot = (float)val;
        }
    }
    return true;
}

// Read the chase stock values from the game's CameraSettings.ini into `out`.
// This is the game's ACTUAL stock for the current build/car; the hardcoded
// kChaseStock constants are only fallbacks and drift from the real values
// (e.g. Low TargetY 0.6988 in INI vs 0.576351 hardcoded = false +0.122 Z).
static bool ReadChaseStockFromIni(ChaseVals out[2])
{
    const std::string path = ChaseSettingsPath();
    if (path.empty()) return false;
    bool ok = false;
    const std::string ini = ReadFileText(path.c_str(), &ok);
    if (!ok) return false;
    for (int sec = 0; sec < 2; sec++)
    {
        struct { const char* key; float* slot; } entries[4] = {
            { "RadiusOffsetGlobal",  &out[sec].rad },
            { "HeightOffsetGlobal",  &out[sec].hgt },
            { "TargetYOffsetGlobal", &out[sec].tgt },
            { "FOV",                 &out[sec].fov },
        };
        for (int e = 0; e < 4; e++)
        {
            std::string needle = ChaseSectionKey(sec, entries[e].key);
            needle += ' ';
            size_t p = ini.find(needle);
            if (p == std::string::npos) continue;
            size_t v = p + needle.size();
            size_t eol = ini.find_first_of("\r\n", v);
            double val = atof(ini.substr(v, eol == std::string::npos ? std::string::npos : eol - v).c_str());
            *entries[e].slot = (float)val;
        }
    }
    return true;
}

// Rewrite the four chase keys for both or one section. Atomic write.
static bool SaveChaseToIni()
{
    const std::string path = ChaseSettingsPath();
    if (path.empty()) return false;

    bool ok = false;
    std::string ini = ReadFileText(path.c_str(), &ok);
    if (!ok)
    {
        // file missing is fine - build a fresh one
        ini.clear();
    }

    for (int sec = 0; sec < 2; sec++)
    {
        struct { const char* key; float val; } entries[4] = {
            { "RadiusOffsetGlobal",  g_chaseVals[sec].rad },
            { "HeightOffsetGlobal",  g_chaseVals[sec].hgt },
            { "TargetYOffsetGlobal", g_chaseVals[sec].tgt },
            { "FOV",                 g_chaseVals[sec].fov },
        };
        for (int e = 0; e < 4; e++)
        {
            std::string needle = ChaseSectionKey(sec, entries[e].key);
            needle += ' ';

            char valbuf[48];
            snprintf(valbuf, sizeof(valbuf), "%s%.6f", needle.c_str(), (double)entries[e].val);

            size_t v = 0;
            bool found = false;
            while (true)
            {
                size_t p = ini.find(needle, v);
                if (p == std::string::npos) break;
                size_t eol = ini.find_first_of("\r\n", p + needle.size());
                ini.replace(p, (eol == std::string::npos ? ini.size() - p : eol - p), valbuf);
                v = p + strlen(valbuf);
                found = true;
            }
            if (!found)
            {
                if (!ini.empty() && ini.back() != '\n') ini += "\n";
                ini += valbuf;
                ini += "\n";
            }
        }
    }

    // ensure the directory exists before writing
    std::string root = GameFolderPath();
    {
        std::string dir = root + "\\mediapc\\Camera";
        CreateDirectoryA((root + "\\mediapc").c_str(), nullptr);
        CreateDirectoryA(dir.c_str(), nullptr);
    }

    return WriteFileText(path.c_str(), ini);
}

// --- automatic chase-variant detection --------------------------------------
static bool ChaseRead(const void* addr, void* dst, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(addr, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), addr, dst, n, &got)) return false;
    return got == n;
}

static inline bool ChaseTripletZero(const float* f)
{
    return fabsf(f[0]) < 1e-6f && fabsf(f[1]) < 1e-6f && fabsf(f[2]) < 1e-6f;
}

// THE source of the stock-value jump. Disassembling the game EXE shows the
// rebind code at file offset 0x15db99b:
//   mov rdx,[rcx+0x530]        ; chase cfg -> config block
//   mov eax,[rdx]     ; mov [rcx+0x5cc],eax   (height)
//   mov eax,[rdx+4]   ; mov [rcx+0x5d4],eax   (radius)
//   mov eax,[rdx+8]   ; mov [rcx+0x5d8],eax   (target-Y)
// So the three stock values live in an ordinary heap block pointed to by
// cfg+0x530. Writing OUR values there makes the game's own rebind copy the
// edited values into the cfg fields on the very first composed frame - no
// polling race, no hook, no jump. This edits DATA only (never code).
// NOTE: the cfg+0x530 source block is NEVER written any more. Patching it
// made the game's own rebind/activation copy our edited values back and
// translate the rig on top of them - the root of the switch ratchet and of
// ZERO not sticking (the game kept re-writing the patched edited source
// over the restored stock fields). The single compose writer below is the
// only writer of the live fields.



// --- authoritative chase-variant detection ----------------------------------
// Universal, robust discovery - tied only to data the game itself exposes and
// to nothing that changes when the player edits chase values:
//   * the two config objects are found by the class-name strings the game
//     stores inside them ("FollowLowCam" / "FollowHighCam"). Those names are
//     fixed game data, independent of the numeric values in the config block.
//   * each object's +0x530 field points at its config block (value-independent);
//   * the ACTIVE object's "+0x48 in-use" field is non-zero, the inactive one's
//     is zero, and both are zero in a driver view - the exact live signal.
// No float signatures, absolute addresses, allocator/page offsets or vtable
// RVAs - nothing tied to one PC, one build's values, or one heap layout.
static uintptr_t s_cfgObj[2] = { 0, 0 };   // [0]=Low, [1]=High
uintptr_t g_chaseCleared[2] = { 0, 0 };    // last-cleared addresses (skip in scan)
static HANDLE    g_chaseScanEvent = nullptr;

// Check a candidate object: at `base` the game keeps a pointer to its config
// block (a code/data pointer into the image) and, a short distance later, the
// class name. Accept only when both hold - that rules out stray string copies.
static bool ChaseObjectValid(uintptr_t base, const char* want)
{
    uintptr_t cfg = 0, vt = 0;
    if (!ChaseRead((void*)base, &vt, sizeof(vt)) || !vt) return false;   // vtable
    if (!ChaseRead((void*)(base + 0x530), &cfg, sizeof(cfg)) || !cfg) return false;
    // A real config pointer points into the game image; decoys that merely
    // contain the class-name string hold ASCII garbage here.
    HMODULE mod = GetModuleHandleW(nullptr);
    if (!mod) return false;
    uintptr_t img = (uintptr_t)mod;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)mod;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)(img + dos->e_lfanew);
    uintptr_t imgEnd = img + nt->OptionalHeader.SizeOfImage;
    if (cfg < img || cfg >= imgEnd) return false;
    // The vtable must also live inside the game image. The real config objects
    // point to a camera vtable there; decoys that merely contain the class-name
    // string hold a heap pointer (which would crash if patched as a vtable).
    if (vt < img || vt >= imgEnd) return false;
    // Name sits just after the config pointer in this object family.
    char nm[16] = {};
    if (!ChaseRead((void*)(base + 0x538), nm, sizeof(nm))) return false;
    size_t wantLen = strlen(want);
    // Exact match with trailing NUL: distinguishes "FollowLow" from the
    // longer "FollowLowCam" definition strings elsewhere in the image.
    return memcmp(nm, want, wantLen) == 0 && nm[wantLen] == 0;
}

// Quick nearby refresh: the game keeps a template/idle pair of FollowLow/
// FollowHigh objects (both +0x48 in-use = 0) and allocates the ACTIVE chase
// config object elsewhere in the same heap region once a car is loaded. If the
// cached pair never gets a non-zero +0x48 pointer while the player is in a
// chase view, scan a few MB around the cached objects for a valid object of
// the same class with a non-zero in-use pointer and adopt it.
static bool ChaseScanNearForActive(int k, const char* want)
{
    uintptr_t center = s_cfgObj[k] ? s_cfgObj[k] : (s_cfgObj[1 - k] ? s_cfgObj[1 - k] : 0);
    if (!center) return false;
    const uintptr_t win = 4u << 20;
    uintptr_t p = center > win ? center - win : 0x10000;
    const uintptr_t hi = center + win;
    const size_t wl = strlen(want);
    while (p < hi)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)p, &mbi, sizeof(mbi))) break;
        const uintptr_t base = (uintptr_t)mbi.BaseAddress;
        const size_t rsz = (size_t)mbi.RegionSize;
        const uintptr_t end = base + rsz;
        const uintptr_t scanEnd = end < hi ? end : hi;
        if (scanEnd > p && mbi.State == MEM_COMMIT &&
            mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE &&
            scanEnd - p <= (12u << 20))
        {
            const size_t len = (size_t)(scanEnd - p);
            std::vector<char> buf(len);
            SIZE_T got = 0;
            if (ReadProcessMemory(GetCurrentProcess(), (void*)p, buf.data(), len, &got) &&
                got >= 0x540)
            {
                for (size_t i = 0; i + wl + 1 <= got; i += 8)
                {
                    if (memcmp(buf.data() + i, want, wl) != 0 || buf[i + wl] != 0) continue;
                    const uintptr_t hit = p + i;
                    if (hit < 0x538) continue;
                    const uintptr_t cand = hit - 0x538;
                    if (cand == s_cfgObj[k]) continue;
                    if (!ChaseObjectValid(cand, want)) continue;
                    uintptr_t inUse = 0;
                    if (!ChaseRead((void*)(cand + 0x48), &inUse, sizeof(inUse)) || !inUse)
                        continue;
                    SLog("chase: active object[%d] %p (inUse) replaces %p\n",
                         k, (void*)cand, (void*)s_cfgObj[k]);
                    s_cfgObj[k] = cand;
                    g_chaseCleared[k] = 0;
                    g_chaseCfgObj[k] = cand;
                    ChaseRead((void*)cand, &g_chaseVtable[k], sizeof(g_chaseVtable[k]));
                    uintptr_t cfg = 0;
                    float rad = 0, hgt = 0, tgt = 0;
                    if (ChaseRead((void*)(cand + 0x530), &cfg, sizeof(cfg)) && cfg &&
                        ChaseRead((void*)(cfg + 0x04), &rad, sizeof(rad)) &&
                        ChaseRead((void*)(cfg + 0x00), &hgt, sizeof(hgt)) &&
                        ChaseRead((void*)(cfg + 0x08), &tgt, sizeof(tgt)))
                    {
                        s_stockY[k] = hgt / 10.0f;
                        s_stockZ[k] = rad;
                        s_stockT[k] = tgt / 10.0f;
                        s_chaseReady[k] = true;
                        SLog("chase fields[%d]: Y=%.5f Z=%.5f T=%.5f\n",
                             k, s_stockY[k], s_stockZ[k], s_stockT[k]);
                    }
                    return true;
                }
            }
        }
        p = end > p ? end : p + 0x1000;
    }
    return false;
}

static void ChaseScanOnce()
{
    const char* names[2] = { "FollowLow", "FollowHigh" };
    // Re-validate previously accepted objects first. They are reallocated on
    // car swap / camera rebind; a cached address then holds garbage (bad tag,
    // zero in-use pointer) which froze the badge at ERROR and the footer. Drop
    // stale ones so the scan below can find their fresh replacements.
    // Clear objects whose class tag / config pointer has gone bad, OR whose
    // +0x48 in-use pointer has been zero for a LONG time (5s). A zero +0x48
    // briefly during a swap transition is normal and must not trigger clearing.
    // The camera car reader reads +0x48 fresh each frame for the footer.
    for (int k = 0; k < 2; k++)
    {
        // Staleness = class tag / config pointer / vtable validation only.
        // Do NOT clear on a zero +0x48 ("in-use") pointer: the INACTIVE
        // variant's +0x48 is zero the whole time the other variant is
        // active. The old 250-tick zero rule cleared the idle variant after
        // ~13 min of play and then cleared it every 2 s forever (the tick
        // counter never reset), triggering a full address-space rescan and
        // an activation-hold re-seed on every cycle.
        const bool stale = s_cfgObj[k] && !ChaseObjectValid(s_cfgObj[k], names[k]);
        if (stale)
        {
            g_chaseCleared[k] = s_cfgObj[k];
            SLog("chase: object[%d] %p went stale, clearing\n", k, (void*)s_cfgObj[k]);
            s_cfgObj[k] = 0;
            s_chaseReady[k] = false;
        }
    }

    // Both objects are present and valid: normally nothing to search for. But
    // if NEITHER cached object has a non-zero +0x48 in-use pointer, they can be
    // the game's idle/template pair (e.g. the game booted straight into a
    // chase view and allocated the real active object elsewhere). Do a cheap
    // nearby scan for an active object before returning; do NOT run the full
    // 4 GB address-space scan here.
    if (s_cfgObj[0] && s_cfgObj[1])
    {
        bool anyInUse = false;
        for (int k = 0; k < 2; k++)
        {
            uintptr_t inUse = 0;
            if (ChaseRead((void*)(s_cfgObj[k] + 0x48), &inUse, sizeof(inUse)) && inUse)
                anyInUse = true;
        }
        if (!anyInUse)
        {
            for (int k = 0; k < 2; k++)
                if (ChaseScanNearForActive(k, names[k])) anyInUse = true;
        }
        for (int k = 0; k < 2; k++)
        {
            g_chaseCfgObj[k] = s_cfgObj[k];
            ChaseRead((void*)s_cfgObj[k], &g_chaseVtable[k], sizeof(g_chaseVtable[k]));
        }
        return;
    }

    // ReadProcessMemory on our own process is fault-proof; scan only ordinary
    // MEM_PRIVATE heap regions in reused chunks, once, then cache the result.
    SYSTEM_INFO si{}; GetSystemInfo(&si);
    char* p = (char*)si.lpMinimumApplicationAddress;
    char* end = (char*)si.lpMaximumApplicationAddress;
    std::vector<char> buf(4u << 20);
    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) { p += 4096; continue; }
        const size_t sz = (size_t)mbi.RegionSize;
        if (sz && sz <= (256u << 20) && mbi.State == MEM_COMMIT &&
            mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE)
        {
            for (size_t off = 0; off + 8 <= sz; )
            {
                size_t len = std::min(sz - off, buf.size());
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), p + off,
                                       buf.data(), len, &got) || got < 8)
                { off += len; continue; }
                for (size_t i = 0; i + 8 <= got; i += 8)
                {
                    // The class name is a byte string; find it directly.
                    for (int k = 0; k < 2; k++)
                    {
                        if (s_cfgObj[k]) continue;
                        size_t wantLen = strlen(names[k]);
                        if (got - i < wantLen) continue;
                        if (memcmp(buf.data() + i, names[k], wantLen) != 0) continue;
                        // The name sits at object+0x538.
                        uintptr_t hit = (uintptr_t)(p + off + i);
                        if (hit < 0x538) continue;
                        uintptr_t base = hit - 0x538;
                        // A previously cleared address can hold a BRAND NEW
                        // object after a swap. Do not skip it by address alone
                        // (that permanently lost the variant when the game
                        // reallocated it at the same address); ChaseObjectValid
                        // still rejects a half-freed one.
                        if (ChaseObjectValid(base, names[k]))
                        {
                            s_cfgObj[k] = base;
                            g_chaseCleared[k] = 0;
                            // Cache this variant's four field stocks once, here.
                            uintptr_t cfg = 0;
                            float rad=0, hgt=0, tgt=0;
                            if (ChaseRead((void*)(base + 0x530), &cfg, sizeof(cfg)) && cfg &&
                                ChaseRead((void*)(cfg + 0x04), &rad, sizeof(rad)) &&
                                ChaseRead((void*)(cfg + 0x00), &hgt, sizeof(hgt)) &&
                                ChaseRead((void*)(cfg + 0x08), &tgt, sizeof(tgt)))
                            {
                                s_stockY[k] = hgt / 10.0f;  // height / 10 (field is 0.0695)
                                s_stockZ[k] = rad;          // radius offset, direct
                                s_stockT[k] = tgt / 10.0f;  // target-Y / 10
                                s_chaseReady[k] = true;
                                SLog("chase fields[%d]: Y=%.5f Z=%.5f T=%.5f\n",
                                     k, s_stockY[k], s_stockZ[k], s_stockT[k]);
                            }
                        }
                    }
                }
                off += got;
            }
        }
        p += sz ? sz : 4096;
    }
    if (s_cfgObj[0] && s_cfgObj[1])
    {
        // Each config object's first qword is the chase camera's vtable.
        for (int k = 0; k < 2; k++)
        {
            g_chaseCfgObj[k] = s_cfgObj[k];
            ChaseRead((void*)s_cfgObj[k], &g_chaseVtable[k], sizeof(g_chaseVtable[k]));
        }
        // Only when something changed - this used to print on every scan.
        static uintptr_t s_loggedObj[2] = { 0, 0 };
        static uintptr_t s_loggedVt[2]  = { 0, 0 };
        if (s_loggedObj[0] != s_cfgObj[0] || s_loggedObj[1] != s_cfgObj[1] ||
            s_loggedVt[0] != g_chaseVtable[0] || s_loggedVt[1] != g_chaseVtable[1])
        {
            s_loggedObj[0] = s_cfgObj[0]; s_loggedObj[1] = s_cfgObj[1];
            s_loggedVt[0] = g_chaseVtable[0]; s_loggedVt[1] = g_chaseVtable[1];
            SLog("chase: cfg objects Low=%p High=%p (vt %p / %p)\n",
                 (void*)s_cfgObj[0], (void*)s_cfgObj[1],
                 (void*)g_chaseVtable[0], (void*)g_chaseVtable[1]);
        }
    }
}

// Waits for the watchdog to signal "a chase view is on screen", then scans
// once. Exits when both objects are found (cached for the whole session).
DWORD WINAPI ChaseObjDiscoverThread(LPVOID)
{
    g_chaseScanEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_chaseScanEvent) return 0;
    // Re-scan continuously: the chase config objects are reallocated on car
    // swap / camera rebind, so a cached address goes stale (tag at +0x530
    // becomes garbage and the in-use pointer clears). ChaseScanOnce already
    // validates the tag before accepting an address, so periodic re-runs keep
    // s_cfgObj fresh and reject stale ones.
    // 60 ms is only a burst limiter: the watchdog requests scans every 2 s in
    // steady state and every 120 ms during a camera-transition window, so this
    // never drives scanning on its own. (It used to be 400 ms, which added
    // another fixed delay on top of the 2 s poll before a newly reallocated
    // active chase object was adopted.)
    for (;;)
    {
        WaitForSingleObject(g_chaseScanEvent, INFINITE);
        ChaseScanOnce();
        Sleep(60);
    }
    return 0;
}

// Solid, view-independent car detection. The local player's car locator
// record is present in memory in EVERY view (chase included). Its layout is:
//   +0x00  seat anchor triple (x, y, z)
//   +0x20  car id string ("NIS_64_ZFD_23", lowercased token == file name)
// Scene props have similar records but their names are NOT in the car catalog
// and their anchors are round constants (0.55, 1.0, 0.85). We accept only a
// record whose name resolves through the built-in car catalog, and whose anchor
// is a real (non-round) seat value. No compose timing, camera cycling or
// file-load ordering - works identically for every car and both chase cams.
// Returns MODE_CHASE_LOW / MODE_CHASE_HIGH when a chase camera is active,
// 0 when no chase object is active (or discovery has not completed yet).
static int ChaseVariantFromObjects()
{
    uintptr_t lo = 0, hi = 0;
    // Hot path: runs every watchdog tick (~60 Hz). The config objects are
    // validated by ChaseScanOnce and kept fresh there; direct reads avoid the
    // old 4x VirtualQuery + 4x ReadProcessMemory syscalls per tick that made
    // this loop consume a measurable slice of a core. A stale/reused object
    // fails the class-name check and reads as 0 (same risk profile as
    // ChaseActiveVariantHot, the writer's hot path).
    if (s_cfgObj[0])
    {
        const char* nm = (const char*)(s_cfgObj[0] + 0x538);
        if (memcmp(nm, "FollowLow", 9) == 0 && nm[9] == 0)
            lo = *(volatile uintptr_t*)(s_cfgObj[0] + 0x48);
    }
    if (s_cfgObj[1])
    {
        const char* nm = (const char*)(s_cfgObj[1] + 0x538);
        if (memcmp(nm, "FollowHigh", 10) == 0 && nm[10] == 0)
            hi = *(volatile uintptr_t*)(s_cfgObj[1] + 0x48);
    }
    static int s_lastLog = -1;
    int cur = (lo ? 1 : 0) | (hi ? 2 : 0);
    if (cur != s_lastLog)
    {
        s_lastLog = cur;
        SLog("chase obj: Low=%d High=%d\n", lo ? 1 : 0, hi ? 1 : 0);
    }
    if (s_cfgObj[0] && s_cfgObj[1])
    {
        if (lo && !hi) return MODE_CHASE_LOW;
        if (hi && !lo) return MODE_CHASE_HIGH;
    }
    return 0;
}

// Read the car id the active chase camera is attached to. The game stores a
// std::string at camera+0x290 holding the current car's file-name id. This is
// the authoritative "which car am I in" source - verified to track swaps
// (CAD_ATSV_16 <-> CAD_CTSVSedan_16). Returns true and fills `out` on success.
static bool ReadChaseCameraCar(char* out, size_t cap)
{
    if (!out || !cap) return false;
    out[0] = 0;
    // Active chase camera = the non-zero +0x48 "in use" pointer of a cfg object.
    uintptr_t cam = 0;
    for (int k = 0; k < 2; k++)
    {
        if (!s_cfgObj[k]) continue;
        uintptr_t p = 0;
        if (ChaseRead((void*)(s_cfgObj[k] + 0x48), &p, sizeof(p)) && p)
        {
            cam = p;
            break;
        }
    }
    if (!cam) return false;

    // cam+0x290 is a POINTER to the car-name std::string. Dereference first.
    uintptr_t strPtr = 0;
    if (!ChaseRead((void*)(cam + 0x290), &strPtr, sizeof(strPtr)) || strPtr < 0x10000) return false;
    // MSVC std::string x64: {data ptr / inline buf [0..0x0f], size @ +0x10, cap @ +0x18}
    unsigned char st[32] = {};
    if (!ChaseRead((void*)strPtr, st, sizeof(st))) return false;
    uintptr_t sz = 0;
    memcpy(&sz, st + 0x10, 8);
    if (sz < 8 || sz > 31) return false;   // car ids are 8-31 chars

    // If cap <= 15 the data is inline (SSO) at +0; else +0 is a data pointer.
    uintptr_t capv = 0;
    memcpy(&capv, st + 0x18, 8);
    const void* data = nullptr;
    if (capv <= 15)
        data = st;                          // SSO: inline buffer
    else
    {
        uintptr_t p = 0;
        memcpy(&p, st, 8);
        if (p < 0x10000) return false;
        data = (const void*)p;
    }
    char buf[32] = {};
    if (!ChaseRead(data, buf, (size_t)sz)) return false;
    buf[sz] = 0;
    // Validate it looks like a car id: xxx_..._dd
    const char* s = buf;
    size_t n = strlen(s);
    if (n < 8 || n > 31) return false;
    size_t u1 = std::string::npos, u2 = std::string::npos;
    for (size_t i = 0; i < n; i++) if (s[i] == '_') { if (u1 == std::string::npos) u1 = i; u2 = i; }
    if (u1 < 2 || u1 > 4 || u2 == u1 || n - u2 != 3) return false;
    if (!isdigit((unsigned char)s[u2+1]) || !isdigit((unsigned char)s[u2+2])) return false;
    strncpy_s(out, cap, s, _TRUNCATE);
    return true;
}

static bool ChaseMode() { return g_mode != MODE_DRIVER; }
static int ChaseSel() { return g_mode == MODE_CHASE_HIGH ? 1 : 0; }

static float ChaseDeltaValue(int axis)
{
    const int s = ChaseSel();
    const ChaseVals& c = g_chaseVals[s];
    const ChaseVals& st = kChaseStock[s];
    switch (axis)
    {
        // X and Y functions swapped: X drives forward/back (stored in `hgt`),
        // Y drives up/down (stored in `rad`). The stored values stay attached
        // to the same function, so existing edits/camera positions are kept.
        case 0: return c.hgt - st.hgt;   // X = forward/back
        case 1: return c.rad - st.rad;   // Y = up/down
        case 2: return c.tgt - st.tgt;
        default: return g_chaseTilt[s];   // T = camera tilt in degrees (+ up)
    }
}
static void ChaseDeltaSet(int axis, float v)
{
    const int s = ChaseSel();
    const ChaseVals& st = kChaseStock[s];
    switch (axis)
    {
        // Swapped with ChaseDeltaValue: X writes the forward/back field,
        // Y writes the up/down field.
        case 0: g_chaseVals[s].hgt = st.hgt + v; break;   // X = forward/back
        case 1: g_chaseVals[s].rad = st.rad + v; break;   // Y = up/down
        case 2: g_chaseVals[s].tgt = st.tgt + v; break;
        default: g_chaseTilt[s] = v; break;   // persisted by the periodic save
    }
}

// Keep the game's per-car camera base table in sync with our target values.
// The table is validated before every write so a freed/reused car allocation
// can never turn this into a wild write. Called from ChaseApplyCore (target
// changes) and from the base-table scanner after discovery.
static void ChaseSyncBaseTable()
{
    uintptr_t p = s_baseTable;
    if (!p) return;

    bool anyKnown = false;
    bool changed = false;
    for (int s = 0; s < 2; s++)
    {
        if (!s_tableStockKnown[s]) continue;
        anyKnown = true;
        const float ty = s_tableStockY[s] + s_deltaY[s];
        const float tz = s_tableStockZ[s] + s_deltaZ[s];
        const float tt = s_tableStockT[s] + s_deltaT[s];
        if (fabsf(ty - s_tableLastY[s]) > 1e-6f ||
            fabsf(tz - s_tableLastZ[s]) > 1e-6f ||
            fabsf(tt - s_tableLastT[s]) > 1e-6f)
            changed = true;
    }
    if (!anyKnown) return;

    // Hot path: ChaseApplyCore runs twice per watchdog tick. Do NOT syscall
    // VirtualQuery/ReadProcessMemory every tick when the target has not
    // changed; validate periodically (2 s) and whenever a write is needed.
    const DWORD now = GetTickCount();
    const bool validate = changed || (now - s_tableSyncAt >= 2000);
    if (!validate) return;
    s_tableSyncAt = now;

    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery((void*)p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)))
    {
        SLog("chase: base table unmapped, clearing\n");
        s_baseTable = 0;
        s_tableSyncAt = 0;
        s_baseTableOwnerCar[0] = 0;
        s_tableHadValue[0] = s_tableHadValue[1] = false;
        ScannerClearDriverBaseTable();
        return;
    }
    for (int s = 0; s < 2; s++)
    {
        if (!s_tableStockKnown[s]) continue;
        const uintptr_t ea = p + (s == 0 ? 0x00 : 0x10);
        float e[3] = {0,0,0};
        if (!ChaseRead((void*)ea, e, sizeof(e))) { s_baseTable = 0; s_tableSyncAt = 0; s_baseTableOwnerCar[0] = 0; s_tableHadValue[0] = s_tableHadValue[1] = false; ScannerClearDriverBaseTable(); return; }
        // An untouched all-zero slot is the game's "computed rest" state for
        // cars whose chase entries ship empty; accept it only before this car
        // has populated the slot (later zeroing = car swap clearing the table).
        const bool zeroE = ChaseTripletZero(e);
        const bool ok = (zeroE && !s_tableHadValue[s]) ||
            (!zeroE &&
             (fabsf(e[0] - s_tableStockY[s]) < 1e-3f || fabsf(e[0] - s_tableLastY[s]) < 1e-3f) &&
             (fabsf(e[1] - s_tableStockZ[s]) < 1e-3f || fabsf(e[1] - s_tableLastZ[s]) < 1e-3f) &&
             (fabsf(e[2] - s_tableStockT[s]) < 1e-3f || fabsf(e[2] - s_tableLastT[s]) < 1e-3f));
        if (!ok)
        {
            SLog("chase: base table content changed (variant %d), clearing\n", s);
            s_baseTable = 0;
            s_tableSyncAt = 0;
            s_baseTableOwnerCar[0] = 0;
            s_tableHadValue[0] = s_tableHadValue[1] = false;
            ScannerClearDriverBaseTable();
            return;
        }
    }
    for (int s = 0; s < 2; s++)
    {
        if (!s_tableStockKnown[s]) continue;
        volatile float* e = (volatile float*)(p + (s == 0 ? 0x00 : 0x10));
        const float ty = s_tableStockY[s] + s_deltaY[s];
        const float tz = s_tableStockZ[s] + s_deltaZ[s];
        const float tt = s_tableStockT[s] + s_deltaT[s];
        if (e[0] != ty) e[0] = ty;
        if (e[1] != tz) e[1] = tz;
        if (e[2] != tt) e[2] = tt;
        s_tableLastY[s] = ty;
        s_tableLastZ[s] = tz;
        s_tableLastT[s] = tt;
        if (!(ty == 0.0f && tz == 0.0f && tt == 0.0f)) s_tableHadValue[s] = true;
    }
}

// Apply the T-axis tilt to the active follow-cam config object. The stock
// value is captured once, the first time a variant goes active, so ZERO/RESET
// (T=0) always restores exactly what the game booted with.
// Compute this variant's edited field values and write them to its config
// object. Shared by the watchdog (per-frame) and the pre-compose hook (first
// frame). `force` skips the periodic throttle so pre-compose always applies.
static void ChaseApplyCore(int s, uintptr_t obj, bool force)
{
    if (s < 0 || s > 1 || !obj || !s_chaseReady[s]) return;
    if (!s_baselineValid[s]) return;   // no baseline for this car yet - wants stay disarmed
    const ChaseVals& c = g_chaseVals[s];
    const ChaseVals& st = kChaseStock[s];
    bool moved = fabsf(c.rad - st.rad) >= 1e-6f || fabsf(c.hgt - st.hgt) >= 1e-6f ||
                 fabsf(c.tgt - st.tgt) >= 1e-6f || fabsf(g_chaseTilt[s]) >= 1e-6f ||
                 fabsf(c.fov - st.fov) >= 1e-6f;
    s_edited[s] = moved;
    {
        static bool s_prevMoved[2] = {false, false};
        if (moved != s_prevMoved[s])
        {
            s_prevMoved[s] = moved;
            SLog("chase: variant[%d] %s (vals rad=%.3f hgt=%.3f tgt=%.3f tilt=%.3f)\n",
                 s, moved ? "edited" : "stock", (double)c.rad, (double)c.hgt,
                 (double)c.tgt, (double)g_chaseTilt[s]);
        }
    }
    (void)force;

    // X = forward/back (radius, stored in `hgt`), Z = height, T = tilt.
    // Y = pure vertical move (stored in `rad`): height (+0x5cc) and look target
    // (+0x5d8) shift together so the view stays level (Z/T move only one of the
    // two, hence they tilt).
    const float vUp = moved ? (c.rad - st.rad) * 0.1f : 0.0f;   // Y slider
    // Offsets relative to whatever the game currently has - never absolute.
    s_deltaY[s] = moved ? (c.tgt - st.tgt) * 0.1f + vUp : 0.0f;
    s_deltaZ[s] = moved ? (c.hgt - st.hgt) : 0.0f;              // X slider
    s_deltaT[s] = moved ? g_chaseTilt[s] * kChaseTiltScale + vUp : 0.0f;
    // Reference want (stock+delta) for the transition-lerp path and the
    // sampler. The compose writer overwrites s_want with the value it
    // actually writes (adopted base+delta) on every compose.
    s_wantY[s] = s_stockY[s] + s_deltaY[s];
    s_wantZ[s] = s_stockZ[s] + s_deltaZ[s];
    s_wantT[s] = s_stockT[s] + s_deltaT[s];
    // Do not re-arm the table scan here: this runs at 60 Hz, so re-arming on
    // every tick turned a failed chase-triplet scan into a ~4 GB full-memory
    // sweep every cooldown period for the rest of the session. Activation /
    // car-change / driver-compose events already arm scans when relevant.
    ChaseSyncBaseTable();
    (void)obj;
}

// Patch the compose vtable of the live chase camera object (cfg+0x48) once it
// appears. This is what lets HookSlot60 run on the game's own compose thread
// and apply our fields BEFORE the camera matrix is built - the only truly
// instant path. The vtable is identified by identity in the hook, so a tag
// mismatch cannot drop it into the driver-camera path that used to crash.
// Find the actual chase CAMERA INSTANCE by its own class tag at +0x610 (the
// same offset ScannerReadCameraMode uses for driver cameras), then patch that
// instance's vtable slot 0x60. cfg+0x48 is NOT the compose object (its slot 0x60
// is an assignment operator), which is why patching it crashed. A real camera
// vtable must pass the >=11-image-slot check, which rejects fake bases.
static void ChaseDiscoverCompose()
{
    static bool done = false;
    if (done) return;
    done = true;

    HMODULE mod = GetModuleHandleW(nullptr);
    if (!mod) return;
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)mod;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    IMAGE_NT_HEADERS64* nt = (IMAGE_NT_HEADERS64*)((BYTE*)mod + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    const uintptr_t img = (uintptr_t)mod;
    const uintptr_t imgEnd = img + nt->OptionalHeader.SizeOfImage;

    const char* names[2] = { "FollowLow", "FollowHigh" };
    SYSTEM_INFO si{}; GetSystemInfo(&si);
    char* p = (char*)si.lpMinimumApplicationAddress;
    char* end = (char*)si.lpMaximumApplicationAddress;
    std::vector<char> buf(4u << 20);
    int patched = 0;

    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) { p += 4096; continue; }
        const size_t sz = (size_t)mbi.RegionSize;
        if (sz && sz <= (256u << 20) && mbi.State == MEM_COMMIT &&
            mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE)
        {
            for (size_t off = 0; off + 16 <= sz; )
            {
                size_t len = std::min(sz - off, buf.size());
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), p + off, buf.data(), len, &got) || got < 16)
                { off += len; continue; }
                for (size_t i = 0; i + 16 <= got; i += 8)
                {
                    for (int k = 0; k < 2; k++)
                    {
                        size_t wl = strlen(names[k]);
                        if (got - i < wl) continue;
                        if (memcmp(buf.data() + i, names[k], wl) != 0) continue;

                        uintptr_t hit = (uintptr_t)(p + off + i);
                        if (hit < 0x610) continue;
                        uintptr_t base = hit - 0x610;      // camera instance base
                        // The same string also sits at config+0x538; that yields
                        // the fake base config-0xD8. Skip it explicitly.
                        bool fake = false;
                        for (int j = 0; j < 2; j++)
                            if (s_cfgObj[j] && base + 0xD8 == s_cfgObj[j]) { fake = true; break; }
                        if (fake) continue;
                        uintptr_t vt = 0;
                        if (!ChaseRead((void*)base, &vt, sizeof(vt)) || !vt) continue;
                        if (vt < img || vt >= imgEnd) continue;
                        uintptr_t slot = 0;
                        if (!ChaseRead((void*)(vt + 0x60), &slot, sizeof(slot)) || !slot) continue;
                        if (slot < img || slot >= imgEnd) continue;

                        if (ProxyPatchChaseVtable((void*)base))
                        {
                            patched++;
                            SLog("chase: COMPOSE patched base=%p vt=%p variant=%d\n",
                                 (void*)base, (void*)vt, k);
                        }
                    }
                }
                off += got;
            }
        }
        p += sz ? sz : 4096;
    }
    SLog("chase: compose scan patched %d\n", patched);
}

static void ChaseEnsureVtable()
{
    // Hook the CONFIG object's own vtable slot 0x60 while the player is really
    // in a car. The config vtable is also used for temporary preview cameras in
    // the garage/autoshow; hooking there writes during construction/teardown
    // and crashes. So: unhook the moment we leave the car, and only re-hook
    // after the car has been stable for 1 s.
    static bool  hooked = false;
    static DWORD inCarSince = 0;

    if (!ScannerInCar())
    {
        if (hooked) { ProxyUnhookConfigVtables(); hooked = false; }
        inCarSince = 0;
        return;
    }
    const DWORD now = GetTickCount();
    if (!inCarSince) inCarSince = now;
    if (!hooked && now - inCarSince < 1000) return;   // let the car load settle

    bool any = false;
    for (int s = 0; s < 2; s++)
    {
        uintptr_t obj = s_cfgObj[s];
        if (!obj) continue;
        if (ProxyPatchConfigVtable((void*)obj)) any = true;
    }
    hooked = any;
}

static void ChaseApplyTilt()
{
    if (!ChaseMode()) return;
    // Apply BOTH variants every tick so the inactive variant's s_want values
    // are never stale. If only the active one were updated, switching to the
    // other variant would write an old/garbage value for one watchdog period
    // (visible jump) until this loop next ran.
    for (int s = 0; s < 2; s++)
        if (s_cfgObj[s]) ChaseApplyCore(s, s_cfgObj[s], false);
    // Chase vtable patching is DISABLED (proven fatal: thunk scan patched
    // 16 unrelated vtables - the pattern matches generic getter thunks -
    // and HookSlot60 misdispatched -> 0xc0000005, 2026-12-13). Do not
    // re-enable ProxyPatchChaseThunks/ProxyPatchChaseVtable from here.
}

// --- SINGLE WRITER ----------------------------------------------------------
// The chase fields are written ONLY by ChaseComposeWriteVariant below.
// Callers: OverlayChasePreCompose / OverlayChaseWriteConfig if their hooks
// fire, and ChaseWriterThread (spin loop) which is the proven-effective
// driver - the config-vtable hook is disabled and the proxy fast path's
// vtable list stays empty, so in practice the thread is the writer and the
// hooks are instant-path bonuses that compute identical targets. No
// source-block patching, no second writer logic. Base adoption (following
// the game's spring rest) happens here too, thresholded so the game's
// one-shot activation translation (measured +0.22755 on T per Low entry) is
// rejected rather than adopted as a new base - adopting it ratcheted T
// every switch.
static inline void ChaseComposeField(volatile float* f, float delta, float& base,
                                     float& lastW, bool& valid, float adoptMax,
                                     float stock, float siblingWant, bool lockBase)
{
    float cur = *f;
    // Seed from this variant's config-derived stock, NEVER from the live
    // field: at first activation (or after a car change) the game carries
    // the OUTGOING variant's spring value into the incoming variant's
    // field (measured: High Y read Low's 0.07343, not its -0.16751), and
    // seeding from cur made High inherit Low's position.
    if (!valid) { base = stock; valid = true; }
    // Thresholded adoption of the game's own spring writes, with a sibling
    // guard: a value sitting closer to the OTHER variant's expected field
    // position than to our last write is the game's activation copy of the
    // sibling, not this variant's spring - reject it and overwrite with
    // our own target below. (Z stock differs by only 0.05 between variants
    // while its adoptMax is 0.25, so the threshold alone cannot reject it.)
    // While a car change is pending, any sane game write is the new car's
    // rest (even if it jumped further than adoptMax from the old car's base),
    // so adopt it unconditionally.
    // When the per-car base table is being patched (lockBase), the base is
    // intentionally fixed to the stock table value: never follow a live write
    // or the target would drift away from what the game loads at activation.
    else if (!lockBase && s_carChangePending && cur != lastW && std::isfinite(cur) && fabsf(cur) < 100.0f) { base = cur; }
    else if (!lockBase && cur != lastW && fabsf(cur - lastW) <= adoptMax &&
             fabsf(cur - siblingWant) > fabsf(cur - lastW)) { base = cur; }
    float target = base + delta;
    if (cur != target) *f = target;
    lastW = target;
}

static void ChaseComposeWriteVariant(int s, uintptr_t obj)
{
    if (s < 0 || s > 1 || !obj || !s_baselineValid[s]) return;
    if (s_carChangePending) return;   // new car loading: leave its live rest untouched
    if (g_chaseVtable[s] && *(volatile uintptr_t*)obj != g_chaseVtable[s]) return;
    ChaseApplyCore(s, obj, true);
    if (s_carChangePending) return;
    // Safety rebase for a variant that became active after a car change
    // without the confirmation capture (or whose live rest was not readable
    // then): anchor the base to the field's current (game) value before the
    // first write. Only consume while the variant is actually in use, so we
    // never adopt an idle/stale field.
    if (s_rebaseLive[s])
    {
        uintptr_t inUse = 0;
        if (ChaseRead((void*)(obj + 0x48), &inUse, sizeof(inUse)) && inUse)
        {
            float ly = 0, lz = 0, lt = 0;
            if (ChaseRead((void*)(obj + kChaseFldY), &ly, sizeof(ly)) &&
                ChaseRead((void*)(obj + kChaseFldZ), &lz, sizeof(lz)) &&
                ChaseRead((void*)(obj + kChaseFldT), &lt, sizeof(lt)) &&
                std::isfinite(ly) && std::isfinite(lz) && std::isfinite(lt) &&
                fabsf(ly) < 100.0f && fabsf(lz) < 100.0f && fabsf(lt) < 100.0f)
            {
                const bool heldY = fabsf(ly - s_lastWY[s]) < 1e-4f;
                const bool heldZ = fabsf(lz - s_lastWZ[s]) < 1e-4f;
                const bool heldT = fabsf(lt - s_lastWT[s]) < 1e-4f;
                s_baseY[s] = heldY ? ly - s_deltaY[s] : ly;
                s_baseZ[s] = heldZ ? lz - s_deltaZ[s] : lz;
                s_baseT[s] = heldT ? lt - s_deltaT[s] : lt;
                s_stockY[s] = s_baseY[s]; s_stockZ[s] = s_baseZ[s]; s_stockT[s] = s_baseT[s];
                s_lastWY[s] = s_baseY[s] + s_deltaY[s];
                s_lastWZ[s] = s_baseZ[s] + s_deltaZ[s];
                s_lastWT[s] = s_baseT[s] + s_deltaT[s];
                s_baseValidW[s][0] = s_baseValidW[s][1] = s_baseValidW[s][2] = true;
                s_rebaseLive[s] = false;
                SLog("chase: rebase[%d] live=(%.5f,%.5f,%.5f) base=(%.5f,%.5f,%.5f) delta=(%.5f,%.5f,%.5f)\n",
                     s, (double)ly, (double)lz, (double)lt,
                     (double)s_baseY[s], (double)s_baseZ[s], (double)s_baseT[s],
                     (double)s_deltaY[s], (double)s_deltaZ[s], (double)s_deltaT[s]);
            }
        }
    }
    const int o = 1 - s;
    const float sibY = s_chaseReady[o] ? s_stockY[o] + s_deltaY[o] : 1e30f;
    const float sibZ = s_chaseReady[o] ? s_stockZ[o] + s_deltaZ[o] : 1e30f;
    const float sibT = s_chaseReady[o] ? s_stockT[o] + s_deltaT[o] : 1e30f;
    const bool lockBase = s_baseTable != 0 && s_tableStockKnown[s];
    ChaseComposeField((volatile float*)(obj + kChaseFldY), s_deltaY[s], s_baseY[s], s_lastWY[s], s_baseValidW[s][0], 0.05f, s_stockY[s], sibY, lockBase);
    ChaseComposeField((volatile float*)(obj + kChaseFldZ), s_deltaZ[s], s_baseZ[s], s_lastWZ[s], s_baseValidW[s][1], 0.25f, s_stockZ[s], sibZ, lockBase);
    ChaseComposeField((volatile float*)(obj + kChaseFldT), s_deltaT[s], s_baseT[s], s_lastWT[s], s_baseValidW[s][2], 0.05f, s_stockT[s], sibT, lockBase);
    s_wantY[s] = s_baseY[s] + s_deltaY[s];
    s_wantZ[s] = s_baseZ[s] + s_deltaZ[s];
    s_wantT[s] = s_baseT[s] + s_deltaT[s];
    // Log every CHANGE of the target (throttled to 100 ms): this is the
    // camera target actually being driven, so a "jump" in the view is always
    // one of these lines. A target that changes twice in quick succession is
    // a reversal (bad base seeding), a single change is the edit landing.
    {
        static float s_logY[2] = {0,0}, s_logZ[2] = {0,0}, s_logT[2] = {0,0};
        static DWORD s_logAt = 0;
        const DWORD nowT = GetTickCount();
        if ((fabsf(s_wantY[s] - s_logY[s]) > 1e-4f ||
             fabsf(s_wantZ[s] - s_logZ[s]) > 1e-4f ||
             fabsf(s_wantT[s] - s_logT[s]) > 1e-4f) && nowT - s_logAt >= 100)
        {
            s_logAt = nowT;
            s_logY[s] = s_wantY[s]; s_logZ[s] = s_wantZ[s]; s_logT[s] = s_wantT[s];
            SLog("chase: target[%d] -> (%.5f,%.5f,%.5f) base=(%.5f,%.5f,%.5f) delta=(%.5f,%.5f,%.5f)\n",
                 s, (double)s_wantY[s], (double)s_wantZ[s], (double)s_wantT[s],
                 (double)s_baseY[s], (double)s_baseZ[s], (double)s_baseT[s],
                 (double)s_deltaY[s], (double)s_deltaZ[s], (double)s_deltaT[s]);
        }
    }
}

// Sole thread driver for the single writer: spins while any variant is
// edited (no sleeps on the edit path), sleeps 1 ms when idle. Event gates
// live inside ChaseComposeWriteVariant (baseline valid + vtable identity).
static volatile bool g_writerStop = false;
// The game's own "variant in use" signal (+0x48 non-zero on the active
// variant's config object), read fault-safely. The writer gates on this
// rather than the panel's g_mode: g_mode lags the activation edge by a
// watchdog poll, and during that lag the game's activation translation
// (Low T writes -0.06710 vs rest 0.06988) renders for several frames
// before the sleeping writer wakes - the visible entry jump.
static int ChaseActiveVariantSafe()
{
    for (int k = 0; k < 2; k++)
    {
        if (!s_cfgObj[k]) continue;
        uintptr_t inUse = 0;
        if (ChaseRead((void*)(s_cfgObj[k] + 0x48), &inUse, sizeof(inUse)) && inUse)
            return k;
    }
    return -1;
}
static bool ChaseAnyInUse() { return ChaseActiveVariantSafe() >= 0; }
// Hot-path variant of the in-use check: direct in-process read, NO
// ReadProcessMemory syscall. The writer thread spins at TIME_CRITICAL;
// RPM per iteration saturated the kernel path and tanked game FPS
// (measured on build 282A0368). Direct dereference matches the risk
// profile of the compose writes themselves (same objects, vtable-checked
// there), and s_cfgObj entries are heap objects validated by the watchdog.
static int ChaseActiveVariantHot()
{
    for (int k = 0; k < 2; k++)
    {
        if (!s_cfgObj[k]) continue;
        if (*(volatile uintptr_t*)(s_cfgObj[k] + 0x48)) return k;
    }
    return -1;
}
// (Diagnostic compose/instance finders removed: read-only probes that produced no usable render-path data. No vtable patching.)
static inline bool ChaseAnyVariantEdited()
{
    for (int s = 0; s < 2; s++)
        if (fabsf(s_deltaY[s]) >= 1e-6f || fabsf(s_deltaZ[s]) >= 1e-6f ||
            fabsf(s_deltaT[s]) >= 1e-6f)
            return true;
    return false;
}
bool OverlayChaseHasEdits()
{
    return ChaseAnyVariantEdited();
}
// ============================================================================
// Per-car camera base table discovery.
//
// The game keeps a per-car camera base table in writable private memory:
//   +0x00  FollowLow  base (Y, Z, T, 0)
//   +0x10  FollowHigh base (Y, Z, T, 0)
//   +0x20  unused slot (four zeros)
//   +0x30  next camera mode base values...
// The values in the Low/High slots are exactly the chase fields' stock live
// rest values. The game reads this table when it activates a chase camera, so
// patching the entries to the edited absolute values makes the game's own
// first frame already edited. We locate it once per car by scanning writable
// private memory for the captured stock triplet and validating the layout.
// ============================================================================
static bool ChaseBaseTableCandidateValid(uintptr_t p, int knownVariant,
                                         float sy, float sz, float st)
{
    if (p < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery((void*)p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        mbi.Type != MEM_PRIVATE || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(mbi.Protect & PAGE_READWRITE))
        return false;
    // Never match the live chase config object's own field window.
    for (int k = 0; k < 2; k++)
        if (s_cfgObj[k] && p > s_cfgObj[k] - 0x2000 && p < s_cfgObj[k] + 0x2000)
            return false;
    float f[16] = {};
    if (!ChaseRead((void*)p, f, sizeof(f))) return false;
    const int off = knownVariant == 0 ? 0 : 4;
    const int oth = knownVariant == 0 ? 4 : 0;
    if (fabsf(f[off + 0] - sy) > 1e-3f || fabsf(f[off + 1] - sz) > 1e-3f ||
        fabsf(f[off + 2] - st) > 1e-3f || fabsf(f[off + 3]) > 1e-5f)
        return false;
    // The other variant must look like a real camera triplet too, and if we
    // already know its stock base it must match exactly. Some cars ship the
    // chase slots as all-zero (the game then computes the rest itself), so an
    // all-zero slot is accepted and populated later from the live rest.
    const bool othZero = ChaseTripletZero(&f[oth]);
    if (!othZero)
    {
        for (int k = 0; k < 3; k++)
            if (!std::isfinite(f[oth + k]) || fabsf(f[oth + k]) > 20.0f) return false;
        if (fabsf(f[oth + 3]) > 1e-5f) return false;
        if (fabsf(f[oth + 0] - f[off + 0]) > 0.5f) return false;
        if (s_tableStockKnown[1 - knownVariant])
        {
            const int os = 1 - knownVariant;
            const bool ok =
                ((fabsf(f[oth + 0] - s_tableStockY[os]) <= 1e-3f || fabsf(f[oth + 0] - s_tableLastY[os]) <= 1e-3f) &&
                 (fabsf(f[oth + 1] - s_tableStockZ[os]) <= 1e-3f || fabsf(f[oth + 1] - s_tableLastZ[os]) <= 1e-3f) &&
                 (fabsf(f[oth + 2] - s_tableStockT[os]) <= 1e-3f || fabsf(f[oth + 2] - s_tableLastT[os]) <= 1e-3f));
            if (!ok) return false;
        }
    }
    // Base of the driver block is a zero run at +0x20..+0x28; the triplets
    // after it must be sane camera offsets. The Hood slot (f11..f13) is a real
    // hood camera: centered laterally, above the car, forward (negative Z).
    if (fabsf(f[8]) > 1e-5f || fabsf(f[9]) > 1e-5f || fabsf(f[10]) > 1e-5f)
        return false;
    if (!std::isfinite(f[11]) || !std::isfinite(f[12]) || !std::isfinite(f[13]))
        return false;
    if (fabsf(f[11]) > 0.10f || f[12] < 0.05f || f[12] > 0.70f ||
        f[13] > -0.10f || f[13] < -1.30f)
        return false;
    for (int k = 12; k < 16; k++)
        if (!std::isfinite(f[k]) || fabsf(f[k]) > 20.0f) return false;
    return true;
}

static uintptr_t ChaseScanForBaseTable(int knownVariant, float sy, float sz, float st)
{
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    char* p = (char*)si.lpMinimumApplicationAddress;
    char* end = (char*)si.lpMaximumApplicationAddress;
    std::vector<char> buf(4u << 20);
    const int off = knownVariant == 0 ? 0 : 4;
    int regions = 0, rawHits = 0;
    unsigned long long totalBytes = 0;
    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) { p += 4096; continue; }
        const size_t rsz = (size_t)mbi.RegionSize;
        if (rsz && rsz <= (256u << 20) && mbi.State == MEM_COMMIT &&
            mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE)
        {
            regions++;
            for (size_t o = 0; o + 0x40 <= rsz; )
            {
                const size_t len = std::min(rsz - o, buf.size());
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), p + o,
                                       buf.data(), len, &got) || got < 0x40)
                {
                    o += len;
                    continue;
                }
                totalBytes += got;
                for (size_t i = 0; i + 0x40 <= got; i += 4)
                {
                    const float* f = (const float*)(buf.data() + i);
                    if (fabsf(f[off + 0] - sy) <= 1e-3f &&
                        fabsf(f[off + 1] - sz) <= 1e-3f &&
                        fabsf(f[off + 2] - st) <= 1e-3f)
                    {
                        const uintptr_t cand = (uintptr_t)(p + o + i);
                        rawHits++;
                        if (ChaseBaseTableCandidateValid(cand, knownVariant, sy, sz, st))
                        {
                            SLog("chase: table scan regions=%d bytes=%lluMB raw=%d -> 0x%llX\n",
                                 regions, totalBytes >> 20, rawHits, (unsigned long long)cand);
                            return cand;
                        }
                        if (rawHits <= 5)
                            SLog("chase: table scan raw candidate 0x%llX rejected (f %.5f %.5f %.5f | %.5f %.5f %.5f | %.5f %.5f %.5f %.5f)\n",
                                 (unsigned long long)cand,
                                 (double)f[0], (double)f[1], (double)f[2],
                                 (double)f[4], (double)f[5], (double)f[6],
                                 (double)f[8], (double)f[9], (double)f[10], (double)f[11]);
                    }
                }
                if (got < len || o + got >= rsz) o = rsz;
                else o += got - 0x40;   // overlap so a candidate cannot straddle chunks
            }
        }
        p += rsz ? rsz : 4096;
    }
    SLog("chase: table scan regions=%d bytes=%lluMB raw=%d -> nothing\n",
         regions, totalBytes >> 20, rawHits);
    return 0;
}

// Variant of the table search driven from a driver-camera stock triplet: the
// same per-car camera base table holds the driver bases at fixed slots
// (Hood f11, Cockpit f15, Dash f18). Used when a car has driver-only saved
// edits and never enters a chase view to trigger the chase-based scan.
static bool ChaseBaseTableDriverCandidateValid(uintptr_t p, int slot,
                                               float sx, float sy, float sz)
{
    if (p < 0x10000 || slot < 11 || slot > 18) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery((void*)p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        mbi.Type != MEM_PRIVATE || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(mbi.Protect & PAGE_READWRITE))
        return false;
    for (int k = 0; k < 2; k++)
        if (s_cfgObj[k] && p > s_cfgObj[k] - 0x2000 && p < s_cfgObj[k] + 0x2000)
            return false;
    float f[24] = {};
    if (!ChaseRead((void*)p, f, sizeof(f))) return false;
    // The live camera field is copied from this table entry, so it must match
    // tightly. The old 1e-3 tolerance let unrelated structs through (e.g.
    // 0.0396 vs 0.04) and patching those crashed the game.
    if (fabsf(f[slot + 0] - sx) > 1e-4f || fabsf(f[slot + 1] - sy) > 1e-4f ||
        fabsf(f[slot + 2] - sz) > 1e-4f)
        return false;
    // Follow Low / Follow High triplets and their zero pads.
    for (int k = 0; k < 3; k++)
        if (!std::isfinite(f[k]) || fabsf(f[k]) > 20.0f) return false;
    if (fabsf(f[3]) > 1e-5f) return false;
    for (int k = 4; k < 7; k++)
        if (!std::isfinite(f[k]) || fabsf(f[k]) > 20.0f) return false;
    if (fabsf(f[7]) > 1e-5f) return false;
    // All-zero chase slots are valid for cars that use the game's computed
    // rest; they are filled from the live rest once the table is accepted.
    const bool lowZero = ChaseTripletZero(&f[0]);
    const bool highZero = ChaseTripletZero(&f[4]);
    if (!lowZero && !highZero && fabsf(f[0] - f[4]) > 0.5f) return false;
    if (!lowZero && s_tableStockKnown[0] &&
        !((fabsf(f[0] - s_tableStockY[0]) <= 1e-3f || fabsf(f[0] - s_tableLastY[0]) <= 1e-3f) &&
          (fabsf(f[1] - s_tableStockZ[0]) <= 1e-3f || fabsf(f[1] - s_tableLastZ[0]) <= 1e-3f) &&
          (fabsf(f[2] - s_tableStockT[0]) <= 1e-3f || fabsf(f[2] - s_tableLastT[0]) <= 1e-3f)))
        return false;
    if (!highZero && s_tableStockKnown[1] &&
        !((fabsf(f[4] - s_tableStockY[1]) <= 1e-3f || fabsf(f[4] - s_tableLastY[1]) <= 1e-3f) &&
          (fabsf(f[5] - s_tableStockZ[1]) <= 1e-3f || fabsf(f[5] - s_tableLastZ[1]) <= 1e-3f) &&
          (fabsf(f[6] - s_tableStockT[1]) <= 1e-3f || fabsf(f[6] - s_tableLastT[1]) <= 1e-3f)))
        return false;
    if (fabsf(f[8]) > 1e-5f || fabsf(f[9]) > 1e-5f || fabsf(f[10]) > 1e-5f)
        return false;
    // Hood/Cockpit/Dash triplets must all be sane and every one of them must
    // be a real (nonzero) camera offset. A zero-heavy window that merely
    // happens to hold the scanned triplet must not pass as the table.
    const int drvSlots[3] = { 11, 15, 18 };
    for (int d = 0; d < 3; d++)
    {
        float mag = 0.0f;
        for (int k = 0; k < 3; k++)
        {
            const float v = f[drvSlots[d] + k];
            if (!std::isfinite(v) || fabsf(v) > 20.0f) return false;
            mag = std::max(mag, fabsf(v));
        }
        if (mag < 0.005f) return false;
    }
    // Hood camera geometry: centered laterally, above the car, forward of the
    // driver. Observed across cars: (0, ~0.17..0.20, ~-0.45..-0.63); bounds are
    // deliberately generous. This rejects unrelated heap windows whose floats
    // coincidentally resemble the scanned mode triplet.
    if (fabsf(f[11]) > 0.10f || f[12] < 0.05f || f[12] > 0.70f ||
        f[13] > -0.10f || f[13] < -1.30f)
        return false;
    return true;
}

static uintptr_t ChaseScanForDriverBaseTable(int slot, float sx, float sy, float sz)
{
    if (slot < 0) return 0;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    char* p = (char*)si.lpMinimumApplicationAddress;
    char* end = (char*)si.lpMaximumApplicationAddress;
    std::vector<char> buf(4u << 20);
    int regions = 0, rawHits = 0;
    unsigned long long totalBytes = 0;
    while (p < end)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) { p += 4096; continue; }
        const size_t rsz = (size_t)mbi.RegionSize;
        if (rsz && rsz <= (256u << 20) && mbi.State == MEM_COMMIT &&
            mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE)
        {
            regions++;
            for (size_t o = 0; o + 0x60 <= rsz; )
            {
                const size_t len = std::min(rsz - o, buf.size());
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), p + o,
                                       buf.data(), len, &got) || got < 0x60)
                {
                    o += len;
                    continue;
                }
                totalBytes += got;
                for (size_t i = 0; i + 0x60 <= got; i += 4)
                {
                    const float* f = (const float*)(buf.data() + i);
                    if (fabsf(f[slot + 0] - sx) <= 1e-4f &&
                        fabsf(f[slot + 1] - sy) <= 1e-4f &&
                        fabsf(f[slot + 2] - sz) <= 1e-4f)
                    {
                        const uintptr_t cand = (uintptr_t)(p + o + i);
                        rawHits++;
                        // Cheap in-buffer layout pre-filter before the
                        // syscall-heavy per-candidate validation. Without it
                        // a zero-heavy signature like Cockpit (0,0,0.04)
                        // matches tens of thousands of windows and does a
                        // VirtualQuery+ReadProcessMemory for each.
                        bool pre = fabsf(f[3]) <= 1e-5f && fabsf(f[7]) <= 1e-5f &&
                                   fabsf(f[8]) <= 1e-5f && fabsf(f[9]) <= 1e-5f &&
                                   fabsf(f[10]) <= 1e-5f &&
                                   fabsf(f[0]) <= 20.0f && fabsf(f[1]) <= 20.0f && fabsf(f[2]) <= 20.0f &&
                                   fabsf(f[4]) <= 20.0f && fabsf(f[5]) <= 20.0f && fabsf(f[6]) <= 20.0f;
                        static const int kDrvSlots[3] = { 11, 15, 18 };
                        for (int d = 0; d < 3 && pre; d++)
                        {
                            float mag = 0.0f;
                            for (int k = 0; k < 3; k++)
                            {
                                const float v = f[kDrvSlots[d] + k];
                                if (!std::isfinite(v) || fabsf(v) > 20.0f) { pre = false; break; }
                                mag = std::max(mag, fabsf(v));
                            }
                            if (mag < 0.005f) pre = false;
                        }
                        if (pre && (fabsf(f[11]) > 0.10f || f[12] < 0.05f || f[12] > 0.70f ||
                                    f[13] > -0.10f || f[13] < -1.30f))
                            pre = false;
                        if (pre && ChaseBaseTableDriverCandidateValid(cand, slot, sx, sy, sz))
                        {
                            SLog("chase: driver table scan regions=%d bytes=%lluMB raw=%d -> 0x%llX\n",
                                 regions, totalBytes >> 20, rawHits, (unsigned long long)cand);
                            return cand;
                        }
                    }
                }
                if (got < len || o + got >= rsz) o = rsz;
                else o += got - 0x60;
            }
        }
        p += rsz ? rsz : 4096;
    }
    SLog("chase: driver table scan regions=%d bytes=%lluMB raw=%d -> nothing\n",
         regions, totalBytes >> 20, rawHits);
    return 0;
}

static DWORD WINAPI ChaseBaseTableScanThread(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    // After a failed full-memory scan, don't immediately retry: the request
    // flags are re-armed by every activation and driver compose, which used to
    // turn a miss into a ~4 GB/300 ms scan loop that tanked the game's FPS.
    // Separate cooldowns: a failed chase-triplet scan (normal for cars whose
    // chase slots ship all-zero) must not block the driver-signature scan that
    // can actually find their table.
    DWORD s_drvCooldownUntil = 0, s_chaseCooldownUntil = 0;
    LONG  s_drvCooldownGen = -1, s_chaseCooldownGen = -1;
    // Once the chase-triplet scan has failed for this car, don't sweep 4 GB
    // again until the car changes (s_tableGen) - even if a stale request flag
    // is set again. The driver-signature scan can still locate the table when
    // a driver camera composes.
    LONG  s_chaseScanBlockedGen = -1;
    LONG  s_drvScanBlockedGen = -1;
    LONG  s_drvAttemptGen = -1;
    int   s_drvAttempts = 0;
    while (!g_writerStop)
    {
        Sleep(s_baseTable ? 500 : 300);
        if (s_baseTable)
        {
            InterlockedExchange(&s_drvScanReq, 0);
            InterlockedExchange(&s_tableScanReq, 0);
            continue;
        }
        if (s_carChangePending) continue;
        const bool drvReq = InterlockedCompareExchange(&s_drvScanReq, 0, 0) != 0;
        const bool chaseReq = ChaseAnyVariantEdited() &&
            (s_tableStockKnown[0] || s_tableStockKnown[1]) &&
            InterlockedCompareExchange(&s_tableScanReq, 0, 0) != 0;
        if (!drvReq && !chaseReq) continue;
        const DWORD nowReq = GetTickCount();
        if (drvReq)
        {
            if (s_drvCooldownGen == s_tableGen && (LONG)(nowReq - s_drvCooldownUntil) < 0)
            {
                InterlockedExchange(&s_drvScanReq, 0);
                continue;
            }
            if (s_drvScanBlockedGen == s_tableGen)
            {
                InterlockedExchange(&s_drvScanReq, 0);
                continue;
            }
            if (s_drvAttemptGen != s_tableGen) { s_drvAttemptGen = s_tableGen; s_drvAttempts = 0; }
            if (s_drvAttempts >= 4)
            {
                s_drvScanBlockedGen = s_tableGen;
                InterlockedExchange(&s_drvScanReq, 0);
                continue;
            }
            s_drvAttempts++;
        }
        else if (s_chaseCooldownGen == s_tableGen && (LONG)(nowReq - s_chaseCooldownUntil) < 0)
        {
            InterlockedExchange(&s_tableScanReq, 0);
            continue;
        }
        if (!drvReq && s_chaseScanBlockedGen == s_tableGen)
        {
            InterlockedExchange(&s_tableScanReq, 0);
            continue;
        }

        if (drvReq)
        {
            const int dslot = (int)s_drvScanSlot;
            const float dx = s_drvScanX, dy = s_drvScanY, dz = s_drvScanZ;
            InterlockedExchange(&s_drvScanReq, 0);
            const LONG gen = s_tableGen;
            SLog("chase: scanning for per-car base table (driver slot %d, base %.5f/%.5f/%.5f)\n",
                 dslot, (double)dx, (double)dy, (double)dz);
            const uintptr_t found = ChaseScanForDriverBaseTable(dslot, dx, dy, dz);
            if (gen != s_tableGen) continue;   // car changed while scanning
            if (found)
            {
                const char* car = ScannerCarId();
                if (!car || !car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0)
                {
                    SLog("chase: per-car base table found at %p but car unknown - retrying\n", (void*)found);
                    continue;
                }
                s_baseTable = found;
                s_tableSyncAt = 0;
                SLog("chase: per-car base table found at %p (driver signature)\n", (void*)found);
                ChasePrimeChaseTableFromSaved(car);
                const int n = ScannerInstallDriverBaseTable(found, car);
                SLog("driver table: installed %d driver entries for %s\n", n, car);
            }
            else
            {
                SLog("chase: base table scan from driver slot %d found nothing\n", dslot);
                s_drvCooldownGen = s_tableGen;
                s_drvCooldownUntil = GetTickCount() + 10000;
            }
            continue;
        }

        int kv = -1;
        float sy = 0, sz = 0, st = 0;
        if (s_tableStockKnown[0]) { kv = 0; sy = s_tableStockY[0]; sz = s_tableStockZ[0]; st = s_tableStockT[0]; }
        else if (s_tableStockKnown[1]) { kv = 1; sy = s_tableStockY[1]; sz = s_tableStockZ[1]; st = s_tableStockT[1]; }
        if (kv < 0) continue;
        InterlockedExchange(&s_tableScanReq, 0);
        const LONG gen = s_tableGen;
        SLog("chase: scanning for per-car base table (variant %d, stock %.5f/%.5f/%.5f)\n",
             kv, (double)sy, (double)sz, (double)st);
        const uintptr_t found = ChaseScanForBaseTable(kv, sy, sz, st);
        if (gen != s_tableGen) continue;   // car changed while scanning
        if (found)
        {
            s_baseTable = found;
            s_tableSyncAt = 0;
            SLog("chase: per-car base table found at %p\n", (void*)found);
            {
                const char* car = ScannerCarId();
                if (car && car[0] && strcmp(car, "?") != 0 && strcmp(car, "(unknown)") != 0)
                {
                    if (s_baseTableOwnerCar[0] && _stricmp(s_baseTableOwnerCar, car) != 0)
                    {
                        volatile float* e = (volatile float*)found;
                        for (int i = 0; i < 8; i++) e[i] = 0.0f;
                        s_tableStockKnown[0] = s_tableStockKnown[1] = false;
                        s_tableHadValue[0] = s_tableHadValue[1] = false;
                        s_tableLastY[0] = s_tableLastZ[0] = s_tableLastT[0] = 1e30f;
                        s_tableLastY[1] = s_tableLastZ[1] = s_tableLastT[1] = 1e30f;
                        SLog("chase: cleared stale chase table slots (owner %s -> %s)\n",
                             s_baseTableOwnerCar, car);
                    }
                    strcpy_s(s_baseTableOwnerCar, sizeof(s_baseTableOwnerCar), car);
                }
                ChaseSyncBaseTable();
                const int n = ScannerInstallDriverBaseTable(found, car);
                SLog("driver table: installed %d driver entries for %s\n", n, car ? car : "(null)");
            }
        }
        else
        {
            SLog("chase: base table scan found nothing (variant %d)\n", kv);
            s_chaseCooldownGen = s_tableGen;
            s_chaseCooldownUntil = GetTickCount() + 10000;
            s_chaseScanBlockedGen = s_tableGen;
        }
    }
    return 0;
}

static DWORD WINAPI ChaseWriterThread(LPVOID)
{
    // 1 ms POLL, NOT A SPIN. Measurements (log watch + thread CPU) show
    // the game only writes the chase fields in its activation burst - not
    // continuously while driving - so holding an edit needs only a cheap
    // poll. The old TIME_CRITICAL spin burned a full core (measured 4.0s
    // CPU / 4s wall) the whole time a chase view was on screen whenever a
    // variant had saved edits, and starved the game on user PCs (reported
    // FPS drops). 1 ms is far below a frame; the activation edge is also
    // written synchronously by the watchdog, so first-frame edits stay
    // instant. When nothing is edited the loop does six float compares and
    // sleeps - effectively zero CPU.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (!g_writerStop)
    {
        DWORD waitMs = 16;
        if (ChaseAnyVariantEdited())
        {
            const int active = ChaseActiveVariantHot();
            if (active >= 0)
            {
                // Write ONLY the active variant. Writing the inactive one
                // pre-sets its fields to rest, destroying the game's spring
                // init at activation and turning the variant transit into
                // an instant cut. STOCK MEANS UNTOUCHED: an unedited
                // variant is never written at all.
                // (Tried keeping the inactive variant's target pre-written:
                // the game re-seeds the incoming fields at activation - the
                // activation hold reads the outgoing rest, not our value -
                // so pre-writing had no effect. Reverted.)
                if (s_cfgObj[active])
                    ChaseComposeWriteVariant(active, s_cfgObj[active]);
                waitMs = 1;
            }
            else if (ChaseMode())
            {
                // Panel says chase but no variant carries the in-use flag
                // (switch transient): hold only variants that have edits.
                for (int s = 0; s < 2; s++)
                {
                    const bool e = fabsf(s_deltaY[s]) >= 1e-6f ||
                                   fabsf(s_deltaZ[s]) >= 1e-6f ||
                                   fabsf(s_deltaT[s]) >= 1e-6f;
                    if (e && s_cfgObj[s]) ChaseComposeWriteVariant(s, s_cfgObj[s]);
                }
                waitMs = 1;
            }
            // In a driver view (no active chase variant) there is nothing to
            // hold, so fall through to the 16 ms idle tick instead of waking
            // 1000x/s for a no-op branch.
        }
        Sleep(waitMs);
    }
    return 0;
}



// Called from the inline compose hook (proxy) on the game's own camera thread,
// right before the chase camera reads its fields. Runs in-process; keeps the
// edits current so the first composed frame is already edited (no jump).
extern "C" void ChaseInlineWrite()
{
    if (!ChaseMode()) return;
    for (int s = 0; s < 2; s++)
    {
        if (!s_cfgObj[s] || !s_baselineValid[s]) continue;
        ChaseApplyCore(s, s_cfgObj[s], true);
    }
}

// Write the edited fields into the LIVE config object passed to the compose
// hook. Its vtable tells us which variant it is; if it is not one of our config
// objects we do nothing. Never touches a cached pointer, so a car load that
// frees/reallocates the config object cannot turn this into a wild write.
void OverlayChaseWriteConfig(void* cfg)
{
    if (!cfg) return;
    const uintptr_t vt = *(volatile uintptr_t*)cfg;
    int s = -1;
    if (vt == g_chaseVtable[0]) s = 0;
    else if (vt == g_chaseVtable[1]) s = 1;
    if (s < 0) return;
    ChaseComposeWriteVariant(s, (uintptr_t)cfg);
}

// (ChaseLerpWrite removed with the lerp detour: code patches and DR
// breakpoints on game threads are detected and the process is killed -
// proven with bare-jmp, 16-byte patch, and touch-nothing handler variants.
// Chase transitions are handled by the spin writer following the game's
// spring transit on the active variant only.)

// Called from the vtable hook BEFORE the game composes a chase camera, so the
// first frame already shows the edited position (no jump). No game FILE write.
void OverlayChasePreCompose(void* cam, const char* mode)
{
    (void)cam;
    (void)mode;
    // The composing chase camera's fields are written by the game at rebind.
    // Write only the variant carrying the in-use flag (fallback: both when
    // the flag is momentarily unreadable). Writing the inactive variant
    // pre-sets its fields to rest and destroys its spring init at the next
    // switch (see ChaseWriterThread). The writer itself keeps the hot path
    // minimal: delta math + raw field writes only, no file IO, no SLog,
    // vtable identity re-checked before touching memory.
    for (int s = 0; s < 2; s++)
    {
        const bool e = fabsf(s_deltaY[s]) >= 1e-6f ||
                       fabsf(s_deltaZ[s]) >= 1e-6f ||
                       fabsf(s_deltaT[s]) >= 1e-6f;
        if (e && s_cfgObj[s]) ChaseComposeWriteVariant(s, s_cfgObj[s]);
    }
}

// Restore the active chase camera's fields to this car's captured baseline.
// ChaseApplyTilt's early-return (all deltas zero) skips writing, so ZERO must
// explicitly write the baseline back; otherwise the camera stays where the
// last slider left it instead of returning to the unmodified position.
static void ChaseRestoreBaseline(int s)
{
    if (s < 0 || s > 1 || !s_cfgObj[s] || !s_baselineValid[s]) return;
    uintptr_t inUse = 0;
    if (!ChaseRead((void*)(s_cfgObj[s] + 0x48), &inUse, sizeof(inUse)) || !inUse) return;
    const uintptr_t obj = s_cfgObj[s];
    // If the base was never anchored onto this car's live rest (ZERO pressed
    // before the first edit/activation), read the live rest now instead of
    // writing the uninitialised base (zeros / previous car's values).
    if (s_rebaseLive[s] || !s_baseValidW[s][0])
    {
        float ly = 0, lz = 0, lt = 0;
        if (ChaseRead((void*)(obj + kChaseFldY), &ly, sizeof(ly)) &&
            ChaseRead((void*)(obj + kChaseFldZ), &lz, sizeof(lz)) &&
            ChaseRead((void*)(obj + kChaseFldT), &lt, sizeof(lt)) &&
            std::isfinite(ly) && std::isfinite(lz) && std::isfinite(lt) &&
            fabsf(ly) < 100.0f && fabsf(lz) < 100.0f && fabsf(lt) < 100.0f)
        {
            s_baseY[s] = ly; s_baseZ[s] = lz; s_baseT[s] = lt;
            s_stockY[s] = ly; s_stockZ[s] = lz; s_stockT[s] = lt;
            s_rebaseLive[s] = false;
        }
    }
    volatile float* fy = (volatile float*)(obj + kChaseFldY);
    volatile float* fz = (volatile float*)(obj + kChaseFldZ);
    volatile float* ft = (volatile float*)(obj + kChaseFldT);
    // Restore the LIVE rest base captured at this car's activation - the
    // game's actual per-car values. NOT the config-derived stock
    // (hgt/10 drifts per car and renders High like Low).
    *fy = s_baseY[s];
    *fz = s_baseZ[s];
    *ft = s_baseT[s];
    s_wantY[s] = s_baseY[s]; s_wantZ[s] = s_baseZ[s]; s_wantT[s] = s_baseT[s];
    s_lastWY[s] = s_baseY[s]; s_lastWZ[s] = s_baseZ[s]; s_lastWT[s] = s_baseT[s];
    s_baseValidW[s][0] = s_baseValidW[s][1] = s_baseValidW[s][2] = true;
    SLog("chase ZERO restored live rest[%d]: Y=%.5f Z=%.5f T=%.5f\n",
         s, (double)s_baseY[s], (double)s_baseZ[s], (double)s_baseT[s]);
}

// Load the saved chase values into the live chase camera right now (LOAD in
// chase mode). ChaseApplyCore recomputes both variants' deltas from the loaded
// values; the active edited variant is written immediately, and if the loaded
// file is stock the active camera is restored to its captured baseline so it
// returns to rest now instead of waiting for the periodic writer.
static void ApplyLoadedChaseNow()
{
    if (!ChaseMode()) return;
    bool wasEdited = false;
    for (int s = 0; s < 2; s++)
        if (fabsf(s_deltaY[s]) >= 1e-6f || fabsf(s_deltaZ[s]) >= 1e-6f ||
            fabsf(s_deltaT[s]) >= 1e-6f)
            wasEdited = true;
    for (int s = 0; s < 2; s++)
        if (s_cfgObj[s]) ChaseApplyCore(s, s_cfgObj[s], true);

    const int active = ChaseActiveVariantHot();
    const int s = active >= 0 ? active : ChaseSel();
    if (s >= 0 && s < 2 && s_cfgObj[s] && s_baselineValid[s])
    {
        const bool edited = fabsf(s_deltaY[s]) >= 1e-6f ||
                            fabsf(s_deltaZ[s]) >= 1e-6f ||
                            fabsf(s_deltaT[s]) >= 1e-6f;
        if (edited)
            ChaseComposeWriteVariant(s, s_cfgObj[s]);
        else if (wasEdited)
            ChaseRestoreBaseline(s);
    }
    // Only the in-use variant's live fields are written. Pre-writing the
    // inactive variant would pre-seed its fields to rest and destroy the
    // game's spring init at activation (same reason ChaseWriterThread writes
    // only the active variant). Its deltas were recomputed above, so the
    // periodic writer applies them if it becomes active.
    SLog("chase load: applied live variant=%d low=(%.3f,%.3f,%.3f,%.3f) high=(%.3f,%.3f,%.3f,%.3f)\n",
         s,
         (double)g_chaseVals[0].rad, (double)g_chaseVals[0].hgt, (double)g_chaseVals[0].tgt,
         (double)g_chaseTilt[0],
         (double)g_chaseVals[1].rad, (double)g_chaseVals[1].hgt, (double)g_chaseVals[1].tgt,
         (double)g_chaseTilt[1]);
}

// Deterministic baseline straight from the game's own config block
// (cfg+0x530): the camera rest values are the block values with height and
// target divided by 10, radius as-is. Verified live on two PCs:
//   Low  block 0.6988 / -0.35 / 0.6988 -> rest 0.06988 / -0.35 / 0.06988
//   High block -1.6751 / -0.3 / -1.804 -> rest -0.16751 / -0.3 / -0.1804
// Unlike sampling the live fields (a spring simulation that keeps moving while
// driving), this cannot capture a transient.
static bool ChaseBaselineFromConfig(int s)
{
    if (s < 0 || s > 1 || !s_cfgObj[s]) return false;
    uintptr_t cfg = 0;
    float hgt = 0, rad = 0, tgt = 0;
    if (!ChaseRead((void*)(s_cfgObj[s] + 0x530), &cfg, sizeof(cfg)) || !cfg) return false;
    if (!ChaseRead((void*)(cfg + 0x00), &hgt, sizeof(hgt)) ||
        !ChaseRead((void*)(cfg + 0x04), &rad, sizeof(rad)) ||
        !ChaseRead((void*)(cfg + 0x08), &tgt, sizeof(tgt))) return false;
    if (!std::isfinite(hgt) || !std::isfinite(rad) || !std::isfinite(tgt)) return false;
    if (fabsf(hgt) > 100.0f || fabsf(rad) > 100.0f || fabsf(tgt) > 100.0f) return false;
    // An all-zero block is a stale/not-yet-valid config pointer (observed
    // for High at session start: baseline captured as 0,0,0). Real stock is
    // never all-zero for either variant - treat it as "not ready" so the
    // delayed live capture below can fill in instead.
    if (hgt == 0.0f && rad == 0.0f && tgt == 0.0f) return false;
    s_stockY[s] = hgt / 10.0f;
    s_stockZ[s] = rad;
    s_stockT[s] = tgt / 10.0f;
    s_baselineValid[s] = true;
    // The config block is NOT this car's live rest (measured Low config
    // 0.06988/-0.35/0.06988 vs live 0.08648/-0.15/-0.30352), so the base is
    // not anchored yet: the first edit (or activation) re-anchors it onto the
    // live field before writing anything. Without this the first slider touch
    // snapped the camera from the live rest to the config values (the
    // "tilt slider jumps the camera" report: T jumped 0.3734 and Y 0.0166 the
    // moment T was touched, even though deltaT was only ~0.01).
    s_baseValidW[s][0] = s_baseValidW[s][1] = s_baseValidW[s][2] = false;
    s_rebaseLive[s] = true;
    s_wantY[s] = s_wantZ[s] = s_wantT[s] = -1e30f;
    SLog("chase baseline[%d] from config: Y=%.5f Z=%.5f T=%.5f\n",
         s, (double)s_stockY[s], (double)s_stockZ[s], (double)s_stockT[s]);
    return true;
}

// Capture the CURRENT car's live chase-field values as the slider baseline.
// The game writes per-car values into the follow camera's +0x5cc/+0x5d4/+0x5d8
// on car swap; a baseline captured once at discovery (from a different car)
// makes any slider move snap the camera to the wrong spot. Re-capture on every
// car change so "slider = 0" means "this car's stock" again.
static void ChaseCaptureBaseline(int s)
{
    if (s < 0 || s > 1 || !s_cfgObj[s]) return;
    // Capture the cfg object's LIVE field values (+0x5cc/+0x5d4/+0x5d8).
    // These are the game's actual per-car values (e.g. +0x5cc=0.22628 for the
    // current car), NOT hgt/10 or hgt. This is the exact value the game has at
    // rest, so a slider delta applied on top of it keeps the camera where it is
    // until the user actually moves the slider.
    float y = 0, z = 0, t = 0;
    if (!ChaseRead((void*)(s_cfgObj[s] + kChaseFldY), &y, sizeof(y)) ||
        !ChaseRead((void*)(s_cfgObj[s] + kChaseFldZ), &z, sizeof(z)) ||
        !ChaseRead((void*)(s_cfgObj[s] + kChaseFldT), &t, sizeof(t))) return;
    if (!std::isfinite(y) || !std::isfinite(z) || !std::isfinite(t)) return;
    if (fabsf(y) > 100.0f || fabsf(z) > 100.0f || fabsf(t) > 100.0f) return;
    if (y == 0.0f && z == 0.0f && t == 0.0f) return;

    // No config-derived "rest-shape" rejection here: per-car live rest is NOT
    // the CameraSettings.ini values (e.g. Silvia High live rest is Y=0.17129 /
    // T=0.04239 vs config-derived -0.16751 / -0.18040). The old check rejected
    // those valid baselines forever, so a variant whose config block was not
    // readable at car load never got a baseline and its saved chase edits
    // never applied. The stability gate below is the real transient guard.

    // Stability gate. The chase camera is SPRING-simulated: the fields move
    // smoothly, so two reads 16 ms apart can agree while the camera is still
    // far from rest. A value only counts as the rest baseline if it stayed
    // identical for 400 ms, otherwise the captured "stock" is a mid-spring
    // value and the first slider touch makes the camera jump.
    static float s_pendY[2] = {0,0}, s_pendZ[2] = {0,0}, s_pendT[2] = {0,0};
    static bool  s_pendValid[2] = {false,false};
    static DWORD s_pendSince[2] = {0,0};
    if (!s_pendValid[s] || y != s_pendY[s] || z != s_pendZ[s] || t != s_pendT[s])
    {
        s_pendY[s] = y; s_pendZ[s] = z; s_pendT[s] = t;
        s_pendValid[s] = true;
        s_pendSince[s] = GetTickCount();
        return;   // try again next tick
    }
    if (GetTickCount() - s_pendSince[s] < 400)
        return;   // steady, but not long enough to prove it is at rest
    s_pendValid[s] = false;

    s_stockY[s] = y;
    s_stockZ[s] = z;
    s_stockT[s] = t;
    s_baselineValid[s] = true;
    // Force the next ChaseApplyTilt to re-evaluate so the new baseline is used.
    s_wantY[s] = s_wantZ[s] = s_wantT[s] = -1e30f;
    SLog("chase baseline[%d] from fields: Y=%.5f Z=%.5f T=%.5f\n", s, y, z, t);
}

// --- axis helpers -------------------------------------------------------
// Axes 0..2 are the position offsets (metres). Axis 3 is the camera pitch
// (degrees). Every slider runs -2..+2; the tilt is scaled to +/-30 degrees
// so that "up" on the slider means "look up".
static const int kAxisCount = 4;
// The tilt axis is implemented inside the dxgi.dll proxy: the vtable
// slot-0x60 hook rotates the camera's look axis around the car's right
// vector right before the game's matrix builder reads it. The game locks
// the cockpit camera to the car (there is no vertical look), so this is the
// only moment it can be applied.
static constexpr bool kTiltAvailable = true;
// The four slider positions either drive the driver-family live memory or
// the chase INI values, depending on the panel mode.
static float AxisValue(int axis)
{
    if (ChaseMode())
        return ChaseDeltaValue(axis);
    if (axis == 0) return g_offX;
    if (axis == 1) return g_offY;
    if (axis == 2) return g_offZ;
    return g_offT;
}
static void SetAxisValue(int axis, float v)
{
    if (ChaseMode())
    {
        ChaseDeltaSet(axis, v);
        return;
    }
    if (axis == 0) g_offX = v;
    else if (axis == 1) g_offY = v;
    else if (axis == 2) g_offZ = v;
    else g_offT = v;
}
static float TiltDegrees() { return g_offT * 15.0f; }

// One line per slider grab with every number involved, so a reported jump can
// be diagnosed from the log alone.
static void ChaseLogSliderTouch(int axis)
{
    if (!ChaseMode()) return;
    const int s = ChaseSel();
    SLog("chase slider touch: variant=%d axis=%d shown=%.4f "
         "sliders=(%.4f,%.4f,%.4f) tilt=%.4f baseline=(%.5f,%.5f,%.5f) "
         "stock=(%.4f,%.4f,%.4f) valid=%d\n",
         s, axis, (double)ChaseDeltaValue(axis),
         (double)g_chaseVals[s].rad, (double)g_chaseVals[s].hgt,
         (double)g_chaseVals[s].tgt, (double)g_chaseTilt[s],
         (double)s_stockY[s], (double)s_stockZ[s], (double)s_stockT[s],
         (double)kChaseStock[s].rad, (double)kChaseStock[s].hgt,
         (double)kChaseStock[s].tgt, s_baselineValid[s] ? 1 : 0);
}

bool                    g_overlayOn = true;
static char             s_lastCar[64] = {0};   // last detected car (for change detection)
static char             s_lastMode[32] = {0};  // the camera those offsets belong to


static std::FILE* g_log = nullptr;   // kept: the FILE* is handed to SLog/ScannerInit further down

// Per-car offset memory (defined further down, next to RefreshBakedFromXml).
static void RememberCar(const char* car);
static bool RestoreCarOffsets(const char* car, const char* mode);
static void ForgetCar(const char* car);
static void SaveAllCarOffsets();

// ---------------------------------------------------------------------------
// Which XML locator drives which camera
// ---------------------------------------------------------------------------
// The game reads these locators when it builds its cameras, so baking an
// offset into the right one is what makes the adjustment survive a restart.
// The table mirrors the game's own camera definition table (CockpitCam,
// HoodCam, BumperHighCam, WheelCam and the locator each of them uses).
// A camera the table does not know yet still works in memory - only APPLY
// (which has to write a file) reports that it has no locator.
// The two interior views (dash and cockpit) are derived from the driver's
// seat locator and share it - the game cannot be coaxed into baking them
// through two separate locators, so APPLY bakes the shared seat locator for
// both. The sliders and the per-camera memory ARE independent for the two.
// They are distinguished at runtime by fixed preset constants in the camera
// object (non-zero at +0xC0/+0xC8 = Dash, zero = Cockpit; both tag "Driver").
struct ModeLocators { const char* mode; const char* locators[3]; };
static const ModeLocators kModeLocators[] = {
    { "Dash",       { "carLocator_seatCamLF", "carLocator_seatCamRF", nullptr } },
    { "Cockpit",    { "carLocator_seatCamLF", "carLocator_seatCamRF", nullptr } },
    { "Hood",       { "carLocator_hood",       nullptr,                nullptr } },
    { "BumperHigh", { "carLocator_bumperF",    nullptr,                nullptr } },
    { "Bumper",     { "carLocator_bumperR",    nullptr,                nullptr } },
    { "BumperLow",  { "carLocator_bumperR",    nullptr,                nullptr } },
    { "Wheel",      { "carLocator_wheelLF",    nullptr,                nullptr } },
    { "Tires",      { "carLocator_wheelLF",    nullptr,                nullptr } },
};
static const int kModeLocatorCount = (int)(sizeof(kModeLocators) / sizeof(kModeLocators[0]));

// The locators of a camera class.
//
// The known classes come from the table above. Any other class is looked up
// in the game's OWN camera definition table - so a camera the game adds
// later (the wheels camera, a chase camera, ...) works without a new build
// of the tool.
static int ModeLocatorsOf(const char* mode, const char** out, int maxOut)
{
    if (!mode || !mode[0] || !out || maxOut <= 0) return 0;
    for (int i = 0; i < kModeLocatorCount; i++)
    {
        if (_stricmp(kModeLocators[i].mode, mode) != 0) continue;
        int n = 0;
        for (int k = 0; k < 3 && kModeLocators[i].locators[k] && n < maxOut; k++)
            out[n++] = kModeLocators[i].locators[k];
        return n;
    }
    static char s_autoLocator[64] = {0};
    if (ScannerClassLocator(mode, s_autoLocator, sizeof(s_autoLocator)) && s_autoLocator[0])
    {
        out[0] = s_autoLocator;
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Camera offset channel
// ---------------------------------------------------------------------------
// The dxgi.dll proxy runs inside the game process. ScannerApply stores the
// offsets, and the proxy hook applies them straight to the game's camera -
// no out-of-process writes, nothing to attach to.
static void PushOffsetsToCam()
{
    // In chase mode, do NOT write the game's CameraSettings.ini. That file is
    // the game's own config; writing our slider deltas into it contaminated the
    // stock TargetY values (-1.804 -> -2.498) and made Z non-zero at startup
    // and the camera position wrong. Chase offsets are already persisted per
    // car in fh6camtool_chase_<car>.txt by APPLY, and applied live to the camera
    // by ChaseApplyTilt. Return without touching the INI.
    if (ChaseMode()) return;
    // Never write while a car/camera change has not been processed yet: a
    // compose can land between this tick's generation read and this call, and
    // pushing the outgoing camera's values into the incoming camera's memory
    // slot corrupts the remembered offsets (this is what migrated tilt
    // between camera modes).
    if (ScannerCarGen() != g_seenCarGen || ScannerModeGen() != g_seenModeGen)
        return;
    // Write to the (car, camera mode) that OWNS the current slider values
    // (s_lastCar/s_lastMode, updated together with g_off* when the watchdog
    // processes a car/mode change), NOT to a freshly read scanner identity.
    // Reading the scanner car here raced with ScannerSetCarFromToken: a tick
    // could pass the generation check with the OLD generation, then read the
    // NEW car id and persist the outgoing car's slider values under the
    // incoming car's key. When the change handler restored the new car it
    // found that poisoned entry and the new car inherited the old car's cam.
    char car[64] = {0};
    char mode[32] = {0};
    strncpy_s(car, sizeof(car), s_lastCar, _TRUNCATE);
    strncpy_s(mode, sizeof(mode), s_lastMode, _TRUNCATE);
    if (!car[0] || !mode[0]) return;
    // an unidentified car has no settings of its own - the placeholders are
    // not names and must not end up in the settings file
    if (strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0) return;
    if (strcmp(car, "LOADING") == 0 || strcmp(car, "GARAGE") == 0) return;
    {
        // Called every watchdog tick (~60 Hz). ScannerSettingsSet builds a
        // string key and locks the settings map; skip it when nothing changed.
        static char  s_pushedCar[64] = {0};
        static char  s_pushedMode[32] = {0};
        static float s_pushedX = 0, s_pushedY = 0, s_pushedZ = 0, s_pushedT = 0;
        static bool  s_pushedValid = false;
        const float t = TiltDegrees();
        if (s_pushedValid && strcmp(s_pushedCar, car) == 0 && strcmp(s_pushedMode, mode) == 0 &&
            s_pushedX == g_offX && s_pushedY == g_offY && s_pushedZ == g_offZ && s_pushedT == t)
            return;
        ScannerSettingsSet(car, mode, g_offX, g_offY, g_offZ, t);
        strcpy_s(s_pushedCar, sizeof(s_pushedCar), car);
        strcpy_s(s_pushedMode, sizeof(s_pushedMode), mode);
        s_pushedX = g_offX; s_pushedY = g_offY; s_pushedZ = g_offZ; s_pushedT = t;
        s_pushedValid = true;
    }
}

// ---------------------------------------------------------------------------
// Status line shown in the footer (transient)
// ---------------------------------------------------------------------------
static DWORD g_statusUntil = 0;
static char  g_statusMsg[128] = {0};
static bool  g_statusError = false;

// centre-panel toast (APPLY feedback: big verdict + a reason line)
static DWORD g_flashUntil = 0;
static char  g_flashMsg[32] = {0};
static char  g_flashWhy[96] = {0};
static bool  g_flashOk = true;
static void ShowFlash(const char* msg, const char* why, bool ok)
{
    strncpy_s(g_flashMsg, sizeof(g_flashMsg), msg, _TRUNCATE);
    strncpy_s(g_flashWhy, sizeof(g_flashWhy), why ? why : "", _TRUNCATE);
    g_flashOk = ok;
    g_flashUntil = GetTickCount() + 1800;
}
// RESET requires a second click within a few seconds of the first
static DWORD g_resetArmedUntil = 0;
static void ShowStatus(const char* msg)
{
    strncpy_s(g_statusMsg, sizeof(g_statusMsg), msg, _TRUNCATE);
    g_statusError = false;
    g_statusUntil = GetTickCount() + 6000;
}
// Red footer message in the "INSERT / F2 to toggle" area.
static void ShowError(const char* msg)
{
    strncpy_s(g_statusMsg, sizeof(g_statusMsg), msg, _TRUNCATE);
    g_statusError = true;
    g_statusUntil = GetTickCount() + 6000;
}

// ---------------------------------------------------------------------------
// Apply: bake the slider offsets into the loose car XML override.
// Reads  mediapc\Cars\<CAR>\Locators.xml  (the override - a stock copy to
// start with), applies the X/Y/Z offsets to carLocator_seatCamLF / RF, writes
// it back, and zeroes the sliders so nothing is applied twice. The game only
// sees the new locator on the next launch.
// ---------------------------------------------------------------------------
static std::string ReadFileText(const char* path, bool* ok)
{
    if (ok) *ok = false;
    FILE* f = fopen(path, "rb");
    if (!f) return std::string();
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::string out((size_t)(n > 0 ? n : 0), '\0');
    size_t got = n > 0 ? fread(&out[0], 1, (size_t)n, f) : 0;
    fclose(f);
    out.resize(got);
    if (ok) *ok = true;
    return out;
}

static bool WriteFileText(const char* path, const std::string& data)
{
    // Atomic write: readers (the game loading a car's Locators.xml while we
    // rebase it) must see either the old complete file or the new complete
    // file, never a half-written one. A torn read of a locator file can
    // corrupt the game's camera/collision data and crash it during a car swap.
    std::string tmp = std::string(path) + ".fh6tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    size_t wrote = fwrite(data.data(), 1, data.size(), f);
    fflush(f);
    fclose(f);
    if (wrote != data.size()) { DeleteFileA(tmp.c_str()); return false; }

    if (MoveFileExA(tmp.c_str(), path,
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;

    // Some volumes/handles reject replace-while-open. Falling back to an
    // in-place write would reintroduce the torn read; leave the old file.
    DeleteFileA(tmp.c_str());
    return false;
}

static bool ReadFloatAttr(const std::string& block, const char* attr, float& out)
{
    size_t p = block.find(attr);
    if (p == std::string::npos) return false;
    size_t v = p + strlen(attr);           // position of the first char of the value
    size_t e = block.find('"', v);         // the closing quote
    if (e == std::string::npos) return false;
    out = (float)atof(block.substr(v, e - v).c_str());
    return true;
}

static bool ReplaceFloatAttr(std::string& block, const char* attr, const char* newVal)
{
    size_t p = block.find(attr);
    if (p == std::string::npos) return false;
    size_t v = p + strlen(attr);           // position of the first char of the value
    size_t e = block.find('"', v);         // the closing quote
    if (e == std::string::npos) return false;
    block.replace(v, e - v, newVal);
    return true;
}

// Write ABSOLUTE locator positions (stock + offset) into both seat-cam
// locators. Absolute assignment makes every apply idempotent: baking the
// same sliders twice in a row produces the same file, not a growing file.
static bool SetLocatorsAbsolute(std::string& xml, const char* car,
                                 const char** locators, int nLoc,
                                 float ox, float oy, float oz)
{
    for (int i = 0; i < nLoc; i++)
    {
        float stock[3] = {0.0f, 0.0f, 0.0f};
        if (!ScannerStockLocator(car, locators[i], stock)) return false;
        std::string marker = std::string("<Name value=\"") + locators[i] + "\"";
        size_t nm = xml.find(marker);
        if (nm == std::string::npos) return false;
        size_t bStart = xml.rfind("<Locator", nm);
        size_t bEnd = xml.find("</Locator>", nm);
        if (bStart == std::string::npos || bEnd == std::string::npos) return false;
        bEnd += (size_t)strlen("</Locator>");

        char nx[40], ny[40], nz[40];
        snprintf(nx, sizeof(nx), "%.6f", (double)(stock[0] + ox));
        snprintf(ny, sizeof(ny), "%.6f", (double)(stock[1] + oy));
        snprintf(nz, sizeof(nz), "%.6f", (double)(stock[2] + oz));
        std::string blk = xml.substr(bStart, bEnd - bStart);
        if (!ReplaceFloatAttr(blk, "value._41=\"", nx)) return false;
        if (!ReplaceFloatAttr(blk, "value._42=\"", ny)) return false;
        if (!ReplaceFloatAttr(blk, "value._43=\"", nz)) return false;

        xml.replace(bStart, bEnd - bStart, blk);
    }
    return true;
}

static std::string GameFolderPath();

// Ensure mediapc\Cars exists (created by the scanner at init when the folder
// allows it - otherwise the tool degrades to camera-only mode with no XML).
// Ensure mediapc\Cars\<CAR>\Locators.xml exists (creating it from the car's
// zip in media\Cars). Seeds a .orig backup next to it so RESET can restore
// stock later. Never overwrites an existing override, never touches stock
// backups that are already there.
static bool EnsureCarOverride(const std::string& dir, const char* car, char* reason, size_t reasonCap)
{
    if (reasonCap) reason[0] = '\0';

    char loose[MAX_PATH];
    snprintf(loose, sizeof(loose), "%s\\mediapc\\Cars\\%s\\Locators.xml", dir.c_str(), car);
    if (GetFileAttributesA(loose) != INVALID_FILE_ATTRIBUTES)
        return true;   // already exists - nothing to create

    if (!ScannerEnsureMediappcCarsDir())
    {
        if (reasonCap) strncpy_s(reason, reasonCap, "mediapc\\Cars not writable", _TRUNCATE);
        return false;
    }

    char carDir[MAX_PATH];
    snprintf(carDir, sizeof(carDir), "%s\\mediapc\\Cars\\%s", dir.c_str(), car);
    if (CreateDirectoryA(carDir, nullptr) == 0 && GetLastError() != ERROR_ALREADY_EXISTS)
    {
        if (reasonCap) strncpy_s(reason, reasonCap, "could not create car override folder", _TRUNCATE);
        return false;
    }
    if (!ScannerFolderWritable(carDir))
    {
        if (reasonCap) strncpy_s(reason, reasonCap, "override folder not writable (check folder permissions)", _TRUNCATE);
        return false;
    }

    char zip[MAX_PATH];
    snprintf(zip, sizeof(zip), "%s\\media\\Cars\\%s.zip", dir.c_str(), car);
    if (GetFileAttributesA(zip) == INVALID_FILE_ATTRIBUTES)
    {
        if (reasonCap) strncpy_s(reason, reasonCap, "car zip not found", _TRUNCATE);
        return false;
    }

    // In-process extraction - works on any machine and any path, even if the
    // folder as a whole is not writable (parent ACL issues surface on the
    // probe we just did, with the reason reported to the user).
    if (!ZipExtractToFile(zip, "locators.xml", loose, reason, reasonCap))
        return false;

    // stock backup for RESET (created on first override creation only)
    char orig[MAX_PATH];
    snprintf(orig, sizeof(orig), "%s\\mediapc\\Cars\\%s\\Locators.xml.orig", dir.c_str(), car);
    if (GetFileAttributesA(orig) == INVALID_FILE_ATTRIBUTES &&
        !CopyFileA(loose, orig, TRUE))
        SLog("apply: warning - could not seed Locators.xml.orig for %s (RESET cannot restore stock for this car)\n", car);

    SLog("apply: auto-created override for %s from %s (stock backup: Locators.xml.orig)\n", car, zip);
    return true;
}

// Restore all tool-managed game files to stock at startup. A Locators.xml is
// "tool-managed" iff it has a .orig sibling (seeded the first time APPLY made
// an override). This guarantees the game's in-memory locator table is always
// stock (it loads from the loose XML at car load, after this runs at overlay
// init), which is the invariant the whole write path relies on: activation
// copies stock fields, the hook/holder add the user's offset exactly once.
// Authoritative edits live in the per-car fh6camtool_car_<car>.txt files.
static void RestoreManagedGameFilesToStock()
{
    std::string root = GameFolderPath();
    if (root.empty()) return;
    char glob[MAX_PATH];
    snprintf(glob, sizeof(glob), "%s\\mediapc\\Cars\\*", root.c_str());
    WIN32_FIND_DATAA fd{};
    HANDLE hFind = FindFirstFileA(glob, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    int restored = 0;
    do
    {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
        char xml[MAX_PATH], orig[MAX_PATH];
        snprintf(xml, sizeof(xml), "%s\\mediapc\\Cars\\%s\\Locators.xml", root.c_str(), fd.cFileName);
        snprintf(orig, sizeof(orig), "%s\\mediapc\\Cars\\%s\\Locators.xml.orig", root.c_str(), fd.cFileName);
        if (GetFileAttributesA(xml) == INVALID_FILE_ATTRIBUTES ||
            GetFileAttributesA(orig) == INVALID_FILE_ATTRIBUTES) continue;
        // Only overwrite if it actually differs from stock.
        bool ok = false;
        std::string cur = ReadFileText(xml, &ok);
        bool ok2 = false;
        std::string stock = ReadFileText(orig, &ok2);
        if (ok && ok2 && cur != stock)
        {
            // CopyFile with bFailIfExists=FALSE cannot overwrite an existing
            // edited file - that failure was silently keeping APPLY edits
            // after "restore". Delete first so the copy always lands.
            DeleteFileA(xml);
            if (CopyFileA(orig, xml, FALSE)) restored++;
            else SLog("startup: could not restore stock Locators.xml for %s\n", fd.cFileName);
        }
    } while (FindNextFileA(hFind, &fd));
    FindClose(hFind);
    SLog("startup: restored %d car override(s) to stock\n", restored);
}

static bool ApplyToCarXml(char* reason, size_t reasonCap)
{
    if (reasonCap) reason[0] = '\0';
    const char* car = ScannerCarId();
    if (!car || !car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0)
    {
        SLog("apply: no detected car - not writing XML\n");
        if (reasonCap) strncpy_s(reason, reasonCap, "no detected car", _TRUNCATE);
        return false;
    }
    const char* mode = ScannerActiveMode();
    const char* locs[4] = {0};
    const int nLoc = ModeLocatorsOf(mode, locs, 4);
    if (nLoc == 0)
    {
        SLog("apply: no locator known for camera '%s' - nothing written\n", mode);
        if (reasonCap) strncpy_s(reason, reasonCap, "no locator for this camera", _TRUNCATE);
        return false;
    }

    float ox = g_offX, oy = g_offY, oz = g_offZ;

    std::string dir = GameFolderPath();
    if (dir.empty())
    {
        SLog("apply: could not resolve the game directory\n");
        if (reasonCap) strncpy_s(reason, reasonCap, "game directory not found", _TRUNCATE);
        return false;
    }
    ScannerEnsureMediappcCarsDir();   // recreate the tree if it was removed mid-session

    char loose[MAX_PATH];
    snprintf(loose, sizeof(loose), "%s\\mediapc\\Cars\\%s\\Locators.xml", dir.c_str(), car);
    if (GetFileAttributesA(loose) == INVALID_FILE_ATTRIBUTES)
    {
        // no override yet - create one straight from the car's zip and apply it
        SLog("apply: no override for %s - auto-creating from zip\n", car);
        if (!EnsureCarOverride(dir, car, reason, reasonCap))
        {
            SLog("apply: could not create override for %s: %s\n", car, reasonCap ? reason : "unknown error");
            return false;
        }
    }
    bool ok = false;
    std::string xml = ReadFileText(loose, &ok);
    if (!ok)
    {
        SLog("apply: failed to read %s\n", loose);
        if (reasonCap) strncpy_s(reason, reasonCap, "could not read override XML", _TRUNCATE);
        return false;
    }
    if (!SetLocatorsAbsolute(xml, car, locs, nLoc, ox, oy, oz))
    {
        SLog("apply: failed to write the %s locators in %s\n", mode, loose);
        if (reasonCap) strncpy_s(reason, reasonCap, "could not write locators in override", _TRUNCATE);
        return false;
    }

    // Do NOT touch the tracked camera base here. The game keeps its own base
    // in memory and only re-reads the XML at car load; overwriting our copy
    // with the XML-derived position made the camera jump on APPLY.

    if (!WriteFileText(loose, xml))
    {
        SLog("apply: failed to write %s\n", loose);
        if (reasonCap) strncpy_s(reason, reasonCap, "could not write override XML", _TRUNCATE);
        return false;
    }

    // remember what WE baked so the resume path never mistakes it for a hand
    // edit - and tell the scanner, so the live camera is written relative to
    // the bake instead of adding it a second time
    RecordToolBake(car, mode, ox, oy, oz);
    ScannerSettingsBakedSet(car, mode, ox, oy, oz, TiltDegrees());

    // Keep the sliders exactly as the user set them - the camera must stay
    // where they put it. The baked XML embodies the offsets, and the overlay
    // always starts with zero sliders on the next launch, so nothing is
    // applied twice. After baking, ZERO means "the baked default".
    PushOffsetsToCam();
    SLog("apply: offsets (%.3f, %.3f, %.3f) baked into %s for %s [%s] - relaunch game to take effect; sliders unchanged\n",
               (double)ox, (double)oy, (double)oz, loose, car, mode);
    if (reasonCap) strncpy_s(reason, reasonCap, "baked to XML", _TRUNCATE);
    return true;
}

// NOTE: bind-time XML rebasing was REMOVED. Rewriting the loose override
// at every bind raced the game's car load: the game loaded stock (startup
// restore), the bind captured the settings bake anyway, and
// base+offset-bake cancelled the resume. The live compose hook now applies
// the resumed offset every frame on the game's stock base, and the loose
// XML only changes via APPLY (edited) / RESET+startup restore (stock).

// ---------------------------------------------------------------------------
// Reset: return the CURRENT car to stock.
// Zeroes all sliders and, if THIS car has an override with a stock backup
// (Locators.xml.orig), overwrites that car's override with the stock file.
// Overrides and memory of every other car are left alone.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Load: restore the last SAVED state into the sliders (undo accidental
// drags/zeroes). The authoritative record is the per-car settings entry:
// the baked XYZ+tilt of the last APPLY (bx,by,bz,bt), falling back to the
// remembered slider values, then to a hand-edited loose XML override.
// The loose XML alone is NOT the source any more: startup restore
// stock-ifies it every launch, which made the old XML-based LOAD zero the
// XYZ sliders (delta of a stock file) while tilt - read from bake memory -
// survived. Restoring all four axes from the same record fixes that.
// ---------------------------------------------------------------------------
static bool LoadSavedOffsets()
{
    const char* car = ScannerCarId();
    if (!car || !car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0)
    {
        SLog("load: no detected car - nothing loaded\n");
        ShowStatus("no detected car");
        return false;
    }
    const char* mode = ScannerActiveMode();
    if (!mode || !mode[0])
    {
        SLog("load: no active camera for %s\n", car);
        ShowStatus("no active camera");
        return false;
    }

    bool have = false;
    const char* src = nullptr;

    // 1) last APPLY bake (positions + tilt, same record for all four axes).
    // An all-zero baked half is NOT a bake: older saves wrote four zeros even
    // when nothing was ever APPLY-baked, and treating that as valid made LOAD
    // restore (0,0,0) instead of the remembered offsets.
    {
        float bx = 0.0f, by = 0.0f, bz = 0.0f, bt = 0.0f;
        bool btValid = false;
        if (ScannerSettingsBakedGet(car, mode, &bx, &by, &bz, &bt, &btValid) &&
            (bx != 0.0f || by != 0.0f || bz != 0.0f || bt != 0.0f))
        {
            g_offX = bx; g_offY = by; g_offZ = bz;
            g_offT = bt / 15.0f;   // bake tilt is in degrees; slider unit is 1/15 of a degree
            have = true;
            src = "last APPLY bake";
        }
    }

    // 2) last saved slider state (kept separately from the live sliders, so
    // pressing ZERO or dragging to zero does not destroy it)
    if (!have)
    {
        float x = 0.0f, y = 0.0f, z = 0.0f, t = 0.0f;
        if (ScannerSettingsSavedGet(car, mode, &x, &y, &z, &t))
        {
            g_offX = x; g_offY = y; g_offZ = z; g_offT = t / 15.0f;
            have = true;
            src = "saved sliders";
        }
    }

    // 3) hand-edited loose XML override (delta vs stock anchors)
    if (!have)
    {
        std::string dir = GameFolderPath();
        char loose[MAX_PATH] = {0};
        if (!dir.empty())
            snprintf(loose, sizeof(loose), "%s\\mediapc\\Cars\\%s\\Locators.xml", dir.c_str(), car);
        bool ok = false;
        std::string xml = loose[0] ? ReadFileText(loose, &ok) : std::string();
        const char* locs[4] = {0};
        const int nLoc = ModeLocatorsOf(mode, locs, 4);
        float cur[3] = {0.0f, 0.0f, 0.0f};
        float stock[3] = {0.0f, 0.0f, 0.0f};
        if (ok && nLoc > 0 &&
            ReadLocatorPos(xml, locs[0], cur) && ScannerStockLocator(car, locs[0], stock))
        {
            g_offX = cur[0] - stock[0];
            g_offY = cur[1] - stock[1];
            g_offZ = cur[2] - stock[2];
            have = true;
            src = "loose XML override";
        }
    }

    if (!have)
    {
        SLog("load: nothing saved for %s [%s] - no bake, no remembered values, no override\n", car, mode);
        ShowError("nothing saved to load");
        return false;
    }

    PushOffsetsToCam();
    SLog("load: offsets (%.3f, %.3f, %.3f) tilt %.1f degrees restored from %s for %s [%s]\n",
         (double)g_offX, (double)g_offY, (double)g_offZ, (double)TiltDegrees(), src, car, mode);
    ShowStatus("saved offsets loaded");
    return true;
}

// Reset: return the CURRENT car to stock. Sliders are always zeroed; if this
// car has an override with a stock backup (.orig) it is restored to stock;
// the per-car memory row and tool-bake marker for this car are dropped.
// Other cars' overrides and memory are never touched.
static void ResetToStock()
{
    g_offX = g_offY = g_offZ = g_offT = 0.0f;
    // If the game has already loaded a baked XML override into this camera,
    // the offset now lives in the camera base itself. Remove it FIRST (while
    // the tracked base still carries it), then push the zeroed sliders - in
    // the other order the bake would be subtracted from the camera twice.
    ScannerSnapToStock();
    PushOffsetsToCam();

    const char* car = ScannerCarId();
    const char* mode = ScannerActiveMode();
    bool carValid = car && car[0] && strcmp(car, "?") != 0 && strcmp(car, "(unknown)") != 0 &&
                    strcmp(car, "LOADING") != 0 && strcmp(car, "GARAGE") != 0 && strcmp(car, "IN MENU") != 0;
    int restored = 0;
    if (carValid)
    {
        // Only THIS camera goes back to stock - the other cameras of the same
        // car keep the offsets that were baked for them.
        const char* locs[4] = {0};
        const int nLoc = ModeLocatorsOf(mode, locs, 4);
        std::string dir = GameFolderPath();
        if (nLoc > 0 && !dir.empty())
        {
            char loose[MAX_PATH];
            snprintf(loose, sizeof(loose), "%s\\mediapc\\Cars\\%s\\Locators.xml", dir.c_str(), car);
            bool ok = false;
            std::string xml = ReadFileText(loose, &ok);
            if (ok)
            {
                // stock position + zero offset == the position the game shipped
                bool wrote = true;
                for (int i = 0; i < nLoc && wrote; i++)
                {
                    float stock[3] = {0.0f, 0.0f, 0.0f};
                    if (!ScannerStockLocator(car, locs[i], stock)) { wrote = false; break; }
                    std::string marker = std::string("<Name value=\"") + locs[i] + "\"";
                    size_t nm = xml.find(marker);
                    if (nm == std::string::npos) { wrote = false; break; }
                    size_t bStart = xml.rfind("<Locator", nm);
                    size_t bEnd = xml.find("</Locator>", nm);
                    if (bStart == std::string::npos || bEnd == std::string::npos) { wrote = false; break; }
                    bEnd += (size_t)strlen("</Locator>");
                    char nx[40], ny[40], nz[40];
                    snprintf(nx, sizeof(nx), "%.6f", (double)stock[0]);
                    snprintf(ny, sizeof(ny), "%.6f", (double)stock[1]);
                    snprintf(nz, sizeof(nz), "%.6f", (double)stock[2]);
                    std::string blk = xml.substr(bStart, bEnd - bStart);
                    if (!ReplaceFloatAttr(blk, "value._41=\"", nx) ||
                        !ReplaceFloatAttr(blk, "value._42=\"", ny) ||
                        !ReplaceFloatAttr(blk, "value._43=\"", nz)) { wrote = false; break; }
                    xml.replace(bStart, bEnd - bStart, blk);
                }
                if (wrote && WriteFileText(loose, xml))
                {
                    restored = 1;
                    // The live camera is corrected separately by
                    // ScannerSnapToStock(); the tracked base must not be
                    // overwritten with XML-space values.
                    SLog("reset: %s locators of %s restored to stock (other cameras untouched)\n", mode, car);
                }
                else
                {
                    SLog("reset: could not restore the %s locators of %s - override left untouched\n", mode, car);
                }
            }
            else if (GetFileAttributesA(loose) != INVALID_FILE_ATTRIBUTES)
            {
                SLog("reset: %s has an override but it could not be read - left untouched\n", car);
            }
            else
            {
                SLog("reset: %s has no override - nothing to restore\n", car);
            }
        }
        ForgetCar(car);
        ForgetToolBake(car, mode);
        SaveAllCarOffsets();
    }
    else
    {
        SLog("reset: no detected car - sliders zeroed, no overrides touched\n");
    }
    SaveAllBakes();
    SLog("reset: sliders zeroed%s\n", restored ? " and this camera restored to stock" : "");
    if (!carValid)
        ShowError("no car detected");   // nothing was wiped - do not claim a reset
    else
        ShowStatus(restored ? "reset to stock" : "sliders reset");
}

// ---------------------------------------------------------------------------
// Resume: when a car is detected with a modified loose XML, set the sliders
// (and keep them) at the baked position. Reads  mediapc\Cars\<CAR>\Locators.xml
// and compares carLocator_seatCamLF's translation against the stock table.
// The scanner subtracts the baked offset when writing carBase, so the XML's
// bake takes effect exactly once and dragging the sliders moves relative to it.
// No loose override -> treated as stock (offsets 0).
// ---------------------------------------------------------------------------
static bool ReadLocatorPos(const std::string& xml, const char* locator, float out[3])
{
    if (!locator) return false;
    std::string marker = std::string("<Name value=\"") + locator + "\"";
    size_t nm = xml.find(marker);
    if (nm == std::string::npos) return false;
    size_t bStart = xml.rfind("<Locator", nm);
    size_t bEnd = xml.find("</Locator>", nm);
    if (bStart == std::string::npos || bEnd == std::string::npos) return false;
    std::string blk = xml.substr(bStart, bEnd - bStart);
    if (!ReadFloatAttr(blk, "value._41=\"", out[0])) return false;
    if (!ReadFloatAttr(blk, "value._42=\"", out[1])) return false;
    if (!ReadFloatAttr(blk, "value._43=\"", out[2])) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Per-car offset memory
// ---------------------------------------------------------------------------
// The sliders are remembered per car, so switching cars and coming back
// restores the view that was set up for that car. The baked loose XML is
// only the *game's* half of the offset (it survives a relaunch); the memory
// is the user's half (it survives a car swap without pressing APPLY).
// Files: <game folder>\fh6camtool_car_<car>.txt (one per car; see scanner.cpp)
//   <car name>\t<x> <y> <z> <tilt in degrees>
// The memory of the per (car, camera) settings lives in the scanner - it is
// what drives the camera every frame, so it has to sit next to it. The
// overlay reads and writes it through the scanner API.

// ---------------------------------------------------------------------------
// Tool-bake tracking
// What this tool itself wrote into each override, so its own bakes are never
// mistaken for a hand edit at resume time (an override whose delta matches
// our own last APPLY is "ours", not the user's). A delta that differs from
// our last bake IS a hand edit, and XML wins - same as before.
// Files: one per car, <data dir>\fh6camtool_bake_<car>.txt  (<car> <cam> <x> <y> <z>)
// The legacy monolith fh6camtool_baked.txt is read once for migration and
// removed after the per-car files are written.
// ---------------------------------------------------------------------------
struct BakeEntry { float x, y, z; };
static std::map<std::string, BakeEntry> g_toolBakes;   // key: "<car>\t<camera>"
static bool g_bakesLoaded = false;
static bool g_bakesDirty = false;

static std::string GameFolderPath()
{
    return ScannerGameDir();             // 8.3-safe: works with non-ASCII paths
}

static std::string BakesFilePath()
{
    std::string dir = ScannerDataDir(true);
    if (dir.empty()) return std::string();
    return dir + "\\fh6camtool_baked.txt";   // legacy monolith (migration source)
}
static std::string LowerAsciiOverlay(std::string s)
{
    for (size_t i = 0; i < s.size(); i++)
        if (s[i] >= 'A' && s[i] <= 'Z') s[i] = (char)(s[i] - 'A' + 'a');
    return s;
}
static std::string CarBakePath(const std::string& car)
{
    return ScannerCarDataPath(car.c_str(), "fh6camtool_bake.txt");
}
static std::vector<std::string> ListCarBakeFiles(const std::string& dir)
{
    std::vector<std::string> out;
    const std::string carsDir = dir + "\\mediapc\\Cars";
    WIN32_FIND_DATAA fd{};
    HANDLE h = FindFirstFileA((carsDir + "\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            const std::string p = carsDir + "\\" + fd.cFileName + "\\fh6camtool_bake.txt";
            if (GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES) out.push_back(p);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    h = FindFirstFileA((dir + "\\fh6camtool_bake_*.txt").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            out.push_back(dir + "\\" + fd.cFileName);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    std::sort(out.begin(), out.end());
    return out;
}
static void ParseBakesFile(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f))
    {
        char name[128] = {0};
        char cam[64] = "Dash";
        float x = 0.0f, y = 0.0f, z = 0.0f;
        // "<car> <x> <y> <z>"  (old, dash only)  or  "<car> <cam> <x> <y> <z>"
        int n = sscanf_s(line, "%127s %63s %f %f %f", name, _countof(name),
                         cam, _countof(cam), &x, &y, &z);
        if (n == 5) { g_toolBakes[std::string(name) + "\t" + cam] = { x, y, z }; }
        else if (n == 4) { g_toolBakes[std::string(name) + "\tDash"] = { x, y, z }; }
    }
    fclose(f);
}
static void LoadAllBakes()
{
    if (g_bakesLoaded) return;
    g_bakesLoaded = true;
    std::string dir = ScannerDataDir(true);
    if (dir.empty()) return;
    // Legacy monolith first (migration source), then per-car files override.
    const std::string legacy = BakesFilePath();
    const bool hadLegacy = !legacy.empty() &&
        GetFileAttributesA(legacy.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (hadLegacy) ParseBakesFile(legacy);
    const std::vector<std::string> files = ListCarBakeFiles(dir);
    for (size_t i = 0; i < files.size(); i++) ParseBakesFile(files[i]);
    // Migrate immediately: write the per-car files (and remove the monolith)
    // now, instead of waiting for the next APPLY/RESET to dirty the bakes.
    if (hadLegacy) { g_bakesDirty = true; SaveAllBakes(); }
}
static void SaveAllBakes()
{
    if (!g_bakesDirty) return;
    std::string dir = ScannerDataDir(true);
    if (dir.empty()) return;

    // Group by car (lowercased for the file name; lines keep the stored
    // car spelling so lookups by the scanner's car id keep working).
    std::map<std::string, std::string> byCar;   // lowercar -> lines
    for (auto it = g_toolBakes.begin(); it != g_toolBakes.end(); ++it)
    {
        // A zero bake is not an edit - no row, no file for that car.
        if (it->second.x == 0.0f && it->second.y == 0.0f && it->second.z == 0.0f) continue;
        std::string key = it->first;
        size_t tab = key.find('\t');
        std::string car = (tab == std::string::npos) ? key : key.substr(0, tab);
        std::string cam = (tab == std::string::npos) ? std::string("Dash") : key.substr(tab + 1);
        // Traffic (AI) cars never get a bake file; see ScannerSettingsSave.
        if (LowerAsciiOverlay(car).find("traffic") != std::string::npos) continue;
        char buf[256];
        snprintf(buf, sizeof(buf), "%s %s %.6f %.6f %.6f\n", car.c_str(), cam.c_str(),
                 (double)it->second.x, (double)it->second.y, (double)it->second.z);
        byCar[LowerAsciiOverlay(car)] += buf;
    }

    const char* kHeader = "# FH6 Cam Tool - last bake per car and camera (x y z)\n";
    bool allOk = true;
    for (auto it = byCar.begin(); it != byCar.end(); ++it)
    {
        const std::string path = CarBakePath(it->first);
        if (path.empty()) { allOk = false; continue; }
        const std::string content = std::string(kHeader) + it->second;
        bool ok = false;
        const std::string existing = ReadFileText(path.c_str(), &ok);
        if (ok && existing == content) continue;
        if (!WriteFileText(path.c_str(), content))
        {
            allOk = false;
            SLog("overlay: could not write %s\n", path.c_str());
        }
    }

    // Cars no longer tracked (RESET) lose their bake file.
    const std::vector<std::string> files = ListCarBakeFiles(dir);
    for (size_t i = 0; i < files.size(); i++)
    {
        const std::string car = ScannerCarFromCarFilePath(files[i], "fh6camtool_bake_");
        if (!car.empty() && byCar.find(car) == byCar.end())
            DeleteFileA(files[i].c_str());
    }

    if (allOk)
    {
        const std::string legacy = BakesFilePath();
        if (!legacy.empty() && GetFileAttributesA(legacy.c_str()) != INVALID_FILE_ATTRIBUTES)
            DeleteFileA(legacy.c_str());
        g_bakesDirty = false;
    }
}
static bool LookupLastBake(const char* car, const char* cam, float* bx, float* by, float* bz)
{
    LoadAllBakes();
    std::string key = std::string(car ? car : "") + "\t" + (cam && cam[0] ? cam : "Dash");
    auto it = g_toolBakes.find(key);
    if (it == g_toolBakes.end()) return false;
    *bx = it->second.x; *by = it->second.y; *bz = it->second.z;
    return true;
}
static void RecordToolBake(const char* car, const char* cam, float x, float y, float z)
{
    if (!car || !car[0]) return;
    LoadAllBakes();
    std::string key = std::string(car) + "\t" + (cam && cam[0] ? cam : "Dash");
    g_toolBakes[key] = { x, y, z };
    g_bakesDirty = true;
    SaveAllBakes();
}
static void ForgetToolBake(const char* car, const char* cam)
{
    LoadAllBakes();
    std::string key = std::string(car ? car : "") + "\t" + (cam && cam[0] ? cam : "Dash");
    if (g_toolBakes.erase(key) > 0) g_bakesDirty = true;
}

// Per-car chase-save file: APPLY writes, LOAD reads, RESET deletes.
// Named by the car id so the footer's car name tells the user exactly which
// file to edit/delete. Works in every view (the id comes from the car, not
// from the active camera).
// The car id the CHASE camera itself reported (raw file-name id). The scanner's
// pretty name can disagree with it, which made LOAD say "cant load" for a file
// that had just been loaded at the car change.
static char s_chaseCarId[64] = {0};

static std::string ChaseValuesPathFor(const char* car)
{
    // Car-specific data never goes in the game root. Without a resolved car
    // there is nothing safe to read or write; callers treat an empty path as
    // "not saved yet" / "cannot save".
    if (!car || !car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0)
        return std::string();
    return ScannerCarDataPath(car, "fh6camtool_chase.txt");
}
static std::string ChaseValuesPath()
{
    return ChaseValuesPathFor(s_chaseCarId[0] ? s_chaseCarId : ScannerCarId());
}
// Save the slider values AND the stock baseline they were measured against.
// The game persists our live-field writes in its own camera settings, so on the
// next launch the live fields already hold the EDITED values. Capturing those
// as the baseline would apply the saved offsets a second time (double offset).
// Storing the baseline with the values makes a resume exact.
static bool SaveChaseValues()
{
    std::string path = ChaseValuesPath();
    if (path.empty()) return false;
    // Never create a file for a car the user did not edit: APPLY on a stock
    // car is a no-op (this is the only place chase files are ever written).
    bool edited = fabsf(g_chaseTilt[0]) >= 1e-6f || fabsf(g_chaseTilt[1]) >= 1e-6f;
    for (int s = 0; s < 2 && !edited; s++)
        edited = fabsf(g_chaseVals[s].rad - kChaseStock[s].rad) >= 1e-6f ||
                 fabsf(g_chaseVals[s].hgt - kChaseStock[s].hgt) >= 1e-6f ||
                 fabsf(g_chaseVals[s].tgt - kChaseStock[s].tgt) >= 1e-6f;
    if (!edited)
    {
        SLog("chase: APPLY skipped - %s has no chase edits\n", ScannerCarId());
        return true;
    }
    char buf[512];
    snprintf(buf, sizeof(buf),
             "low %.6f %.6f %.6f %.6f %.6f %.6f %.6f\n"
             "high %.6f %.6f %.6f %.6f %.6f %.6f %.6f\n",
             (double)g_chaseVals[0].rad, (double)g_chaseVals[0].hgt,
             (double)g_chaseVals[0].tgt, (double)g_chaseTilt[0],
             (double)s_stockY[0], (double)s_stockZ[0], (double)s_stockT[0],
             (double)g_chaseVals[1].rad, (double)g_chaseVals[1].hgt,
             (double)g_chaseVals[1].tgt, (double)g_chaseTilt[1],
             (double)s_stockY[1], (double)s_stockZ[1], (double)s_stockT[1]);
    bool ok = WriteFileText(path.c_str(), buf);
    SLog("chase: APPLY %s %s\n", ok ? "saved" : "FAILED to save", path.c_str());
    return ok;
}
static bool LoadChaseValuesFromPath(const std::string& path)
{
    if (path.empty()) return false;
    bool ok = false;
    std::string s = ReadFileText(path.c_str(), &ok);
    if (!ok) return false;
    float r,h,t,tilt,by,bz,bt;
    bool got = false;
    int n;
    // Find each line explicitly: sscanf(s, "high ...") would fail because the
    // file starts with the "low" line (HIGH was silently never loaded).
    const char* pLow  = strstr(s.c_str(), "low ");
    const char* pHigh = strstr(s.c_str(), "high ");
    if (pLow)
    {
        by=0; bz=0; bt=0;
        n = sscanf(pLow, "low %f %f %f %f %f %f %f", &r,&h,&t,&tilt,&by,&bz,&bt);
        if (n == 7 || n == 4)
        {
            g_chaseVals[0] = { r, h, t, g_chaseVals[0].fov };
            g_chaseTilt[0] = tilt;
            // Saved stock baselines are NOT restored: old files hold zeros or
            // default-config values, and a wrong baseline offsets the camera
            // until the next slider touch. Captured live each session instead.
            got = true;
        }
    }
    if (pHigh)
    {
        by=0; bz=0; bt=0;
        n = sscanf(pHigh, "high %f %f %f %f %f %f %f", &r,&h,&t,&tilt,&by,&bz,&bt);
        if (n == 7 || n == 4)
        {
            g_chaseVals[1] = { r, h, t, g_chaseVals[1].fov };
            g_chaseTilt[1] = tilt;
            got = true;
        }
    }
    return got;
}
static bool LoadChaseValues()
{
    return LoadChaseValuesFromPath(ChaseValuesPath());
}
static bool LoadChaseValuesForCar(const char* car)
{
    return LoadChaseValuesFromPath(ChaseValuesPathFor(car));
}

// Resolve a variant's per-car chase rest (the values the game would load at
// activation when the base-table slot is empty). Prefers an already-captured
// rest; otherwise reads the live chase fields (seeded by the game with this
// car's rest) and strips our own held delta if the fields still hold a write.
static bool ChaseResolveVariantRest(int s, float out[3], bool* fromLive)
{
    if (s < 0 || s > 1) return false;
    if (fromLive) *fromLive = false;
    if (s_tableStockKnown[s] &&
        !(s_tableStockY[s] == 0.0f && s_tableStockZ[s] == 0.0f && s_tableStockT[s] == 0.0f))
    {
        out[0] = s_tableStockY[s]; out[1] = s_tableStockZ[s]; out[2] = s_tableStockT[s];
        return true;
    }
    if (s_cfgObj[s])
    {
        float ly = 0, lz = 0, lt = 0;
        if (ChaseRead((void*)(s_cfgObj[s] + kChaseFldY), &ly, sizeof(ly)) &&
            ChaseRead((void*)(s_cfgObj[s] + kChaseFldZ), &lz, sizeof(lz)) &&
            ChaseRead((void*)(s_cfgObj[s] + kChaseFldT), &lt, sizeof(lt)) &&
            std::isfinite(ly) && std::isfinite(lz) && std::isfinite(lt) &&
            fabsf(ly) < 100.0f && fabsf(lz) < 100.0f && fabsf(lt) < 100.0f &&
            !(ly == 0.0f && lz == 0.0f && lt == 0.0f))
        {
            const bool heldY = fabsf(ly - s_lastWY[s]) < 1e-4f;
            const bool heldZ = fabsf(lz - s_lastWZ[s]) < 1e-4f;
            const bool heldT = fabsf(lt - s_lastWT[s]) < 1e-4f;
            out[0] = heldY ? ly - s_deltaY[s] : ly;
            out[1] = heldZ ? lz - s_deltaZ[s] : lz;
            out[2] = heldT ? lt - s_deltaT[s] : lt;
            if (std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]) &&
                fabsf(out[0]) < 100.0f && fabsf(out[1]) < 100.0f && fabsf(out[2]) < 100.0f)
            {
                if (fromLive) *fromLive = true;
                return true;
            }
        }
    }
    return false;
}

// Called when the base table is discovered from a driver-camera compose,
// BEFORE the first chase activation for this car. Loads the car's saved chase
// values and patches the Low/High table entries so the game's first chase
// activation already loads the edited chase positions. The chase car-change
// commit later recognises the primed table (s_tablePrimedCar) and keeps it.
// Cars whose Low/High slots ship all-zero get the slot filled from the live
// rest: a nonzero slot overrides the game's computed rest at activation.
static void ChasePrimeChaseTableFromSaved(const char* car)
{
    if (!s_baseTable || !car || !car[0]) return;
    // The game reuses the table allocation across car swaps and rewrites only
    // the driver slots. If this table was last patched for a different car,
    // zero its chase slots so stale values from that car cannot be mistaken
    // for this car's rest (which made chase cameras inherit the old car's
    // rest, and made the game load that stale value at activation).
    if (s_baseTableOwnerCar[0] && _stricmp(s_baseTableOwnerCar, car) != 0)
    {
        volatile float* e = (volatile float*)s_baseTable;
        for (int i = 0; i < 8; i++) e[i] = 0.0f;   // Low + pad, High + pad
        s_tableStockKnown[0] = s_tableStockKnown[1] = false;
        s_tableHadValue[0] = s_tableHadValue[1] = false;
        s_tableLastY[0] = s_tableLastZ[0] = s_tableLastT[0] = 1e30f;
        s_tableLastY[1] = s_tableLastZ[1] = s_tableLastT[1] = 1e30f;
        SLog("chase: cleared stale chase table slots (owner %s -> %s)\n",
             s_baseTableOwnerCar, car);
    }
    strcpy_s(s_baseTableOwnerCar, sizeof(s_baseTableOwnerCar), car);
    if (s_lastCarFromCam[0] && _stricmp(s_lastCarFromCam, car) == 0)
    {
        // Chase for this car already committed; just keep the table in sync.
        ChaseSyncBaseTable();
        return;
    }
    if (s_tablePrimedChase && s_tablePrimedCar[0] &&
        _stricmp(s_tablePrimedCar, car) == 0 &&
        s_tableStockKnown[0] && s_tableStockKnown[1])
    {
        ChaseSyncBaseTable();
        return;
    }
    float low[3] = {0,0,0}, high[3] = {0,0,0};
    if (!ChaseRead((void*)(s_baseTable + 0x00), low, sizeof(low)) ||
        !ChaseRead((void*)(s_baseTable + 0x10), high, sizeof(high)))
        return;
    float rest[2][3] = {};
    bool resolved[2] = { false, false };
    bool zeroOrigin[2] = { false, false };
    const float* slots[2] = { low, high };
    for (int s = 0; s < 2; s++)
    {
        if (!ChaseTripletZero(slots[s]))
        {
            bool ok = true;
            for (int k = 0; k < 3; k++)
                if (!std::isfinite(slots[s][k]) || fabsf(slots[s][k]) > 20.0f) ok = false;
            if (!ok) return;
            rest[s][0] = slots[s][0]; rest[s][1] = slots[s][1]; rest[s][2] = slots[s][2];
            resolved[s] = true;
            continue;
        }
        // Empty chase slot: the game computes the rest itself. Use the live
        // per-car rest so the slot can be patched like any other car's.
        if (ChaseResolveVariantRest(s, rest[s], nullptr))
        {
            resolved[s] = true;
            zeroOrigin[s] = true;
        }
        else
        {
            SLog("chase: base table slot %d is empty and no live rest available - leaving it untouched\n", s);
        }
    }
    // Even when both chase slots are empty and no live rest is readable yet
    // (early load), remember this car's table so the car-change commit keeps
    // it and fills the slots from the live rest instead of re-scanning.
    g_chaseVals[0] = kChaseStock[0];
    g_chaseVals[1] = kChaseStock[1];
    g_chaseTilt[0] = g_chaseTilt[1] = 0.0f;
    const bool loaded = LoadChaseValuesForCar(car);

    for (int s = 0; s < 2; s++)
    {
        if (!resolved[s])
        {
            s_tableStockKnown[s] = false;
            s_baselineValid[s] = false;
            s_rebaseLive[s] = true;
            s_edited[s] = false;
            s_deltaY[s] = s_deltaZ[s] = s_deltaT[s] = 0.0f;
            s_wantY[s] = s_wantZ[s] = s_wantT[s] = -1e30f;
            s_lastWY[s] = s_lastWZ[s] = s_lastWT[s] = 1e30f;
            continue;
        }
        s_tableStockY[s] = rest[s][0]; s_tableStockZ[s] = rest[s][1]; s_tableStockT[s] = rest[s][2];
        s_tableStockKnown[s] = true;
        // Zero-origin slots must be written even when the variant is unedited;
        // a far sentinel makes ChaseSyncBaseTable treat the target as changed.
        if (zeroOrigin[s])
        {
            s_tableLastY[s] = s_tableLastZ[s] = s_tableLastT[s] = 1e30f;
            s_tableHadValue[s] = false;
        }
        else
        {
            s_tableLastY[s] = rest[s][0]; s_tableLastZ[s] = rest[s][1]; s_tableLastT[s] = rest[s][2];
            s_tableHadValue[s] = true;
        }
        const ChaseVals& c = g_chaseVals[s];
        const ChaseVals& st = kChaseStock[s];
        const bool moved = fabsf(c.rad - st.rad) >= 1e-6f ||
                           fabsf(c.hgt - st.hgt) >= 1e-6f ||
                           fabsf(c.tgt - st.tgt) >= 1e-6f ||
                           fabsf(g_chaseTilt[s]) >= 1e-6f ||
                           fabsf(c.fov - st.fov) >= 1e-6f;
        const float vUp = moved ? (c.rad - st.rad) * 0.1f : 0.0f;
        s_edited[s] = moved;
        s_deltaY[s] = moved ? (c.tgt - st.tgt) * 0.1f + vUp : 0.0f;
        s_deltaZ[s] = moved ? (c.hgt - st.hgt) : 0.0f;
        s_deltaT[s] = moved ? g_chaseTilt[s] * kChaseTiltScale + vUp : 0.0f;
        s_stockY[s] = s_tableStockY[s]; s_stockZ[s] = s_tableStockZ[s]; s_stockT[s] = s_tableStockT[s];
        s_baseY[s] = s_tableStockY[s];  s_baseZ[s] = s_tableStockZ[s];  s_baseT[s] = s_tableStockT[s];
        s_wantY[s] = s_baseY[s] + s_deltaY[s];
        s_wantZ[s] = s_baseZ[s] + s_deltaZ[s];
        s_wantT[s] = s_baseT[s] + s_deltaT[s];
        s_lastWY[s] = s_wantY[s]; s_lastWZ[s] = s_wantZ[s]; s_lastWT[s] = s_wantT[s];
        s_baseValidW[s][0] = s_baseValidW[s][1] = s_baseValidW[s][2] = true;
        s_baselineValid[s] = true;
        s_rebaseLive[s] = false;
    }
    ChaseSyncBaseTable();
    s_tablePrimedChase = true;
    strcpy_s(s_tablePrimedCar, sizeof(s_tablePrimedCar), car);
    SLog("chase: pre-primed table for %s (saved=%d, zeroSlot=%d/%d) low=(%.5f,%.5f,%.5f) high=(%.5f,%.5f,%.5f)\n",
         car, loaded ? 1 : 0, zeroOrigin[0] ? 1 : 0, zeroOrigin[1] ? 1 : 0,
         (double)s_wantY[0], (double)s_wantZ[0], (double)s_wantT[0],
         (double)s_wantY[1], (double)s_wantZ[1], (double)s_wantT[1]);
}
// Remove ALL saved view data for a specific car: the per-car chase file,
// every camera mode's offsets (fh6camtool_car_<car>.txt), and every camera
// mode's recorded bake (fh6camtool_bake_<car>.txt). The maps are cleared
// and saved (which deletes the per-car files as orphans), and step 4 then
// deletes the car's text files explicitly as the guarantee: after RESET
// nothing of this car exists on disk to resume from. RESET uses this so a
// car goes back to pure stock across every view, not just the active one.
static void DeleteAllCarViewData(const char* car)
{
    if (!car || !car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0)
        return;

    // 1) per-car chase file (new per-car folder + legacy root/generic files)
    std::string dir = ScannerDataDir(true);
    {
        std::string chase = ScannerCarDataPath(car, "fh6camtool_chase.txt");
        if (!chase.empty()) DeleteFileA(chase.c_str());
    }
    if (!dir.empty())
    {
        DeleteFileA((dir + "\\fh6camtool_chase_" + car + ".txt").c_str());
        DeleteFileA((dir + "\\fh6camtool_chase.txt").c_str());
        DeleteFileA((dir + "\\fh6camtool_chasetilt.txt").c_str());
    }

    // 2) all camera modes' offsets
    ScannerSettingsForgetCar(car);
    ScannerSettingsSave();

    // 3) all camera modes' recorded bakes (case-insensitive car match: the
    //    stored spelling and the detected spelling can differ in case)
    LoadAllBakes();
    const std::string prefix = LowerAsciiOverlay(car) + "\t";
    for (auto it = g_toolBakes.begin(); it != g_toolBakes.end(); )
    {
        const std::string keyLower = LowerAsciiOverlay(it->first);
        if (keyLower.compare(0, prefix.size(), prefix) == 0) it = g_toolBakes.erase(it);
        else ++it;
    }
    g_bakesDirty = true;
    SaveAllBakes();

    // 4) Explicitly wipe this car's saved-text files. The saves above delete
    //    them as orphans once the car leaves the maps; this is the belt-and-
    //    braces guarantee (and it also covers a file left by an older build
    //    whose rows the maps no longer hold). Zero rows are never re-saved,
    //    so the periodic save cannot resurrect the file afterwards.
    {
        std::vector<std::string> files;
        const char* names[3] = {
            "fh6camtool_car.txt", "fh6camtool_bake.txt", "fh6camtool_chase.txt"
        };
        for (int i = 0; i < 3; i++)
        {
            std::string p = ScannerCarDataPath(car, names[i]);
            if (!p.empty()) files.push_back(p);
        }
        if (!dir.empty())
        {
            const std::string lower = LowerAsciiOverlay(car);
            files.push_back(dir + "\\fh6camtool_car_" + lower + ".txt");
            files.push_back(dir + "\\fh6camtool_bake_" + lower + ".txt");
            files.push_back(dir + "\\fh6camtool_chase_" + lower + ".txt");
            files.push_back(dir + "\\fh6camtool_chase_" + car + ".txt");
        }
        int removed = 0;
        for (size_t i = 0; i < files.size(); i++)
        {
            if (GetFileAttributesA(files[i].c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            if (DeleteFileA(files[i].c_str())) removed++;
            else SLog("reset: could not delete %s\n", files[i].c_str());
        }
        SLog("reset: wiped saved text for %s (%d file(s) removed, nothing left to resume)\n",
             car, removed);
    }
}

static void SaveAllCarOffsets()
{
    ScannerSettingsSave();
    // Chase values are saved ONLY when APPLY is pressed - no periodic write.
}

// Store the current slider values under (car, camera). An empty name or the
// placeholder names are ignored - there is nothing to remember them for.
static void RememberCamera(const char* car, const char* mode)
{
    if (!car || !car[0] || !mode || !mode[0]) return;
    if (strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0) return;
    float x = 0.0f, y = 0.0f, z = 0.0f, tilt = 0.0f;
    ScannerSettingsGet(car, mode, &x, &y, &z, &tilt);
    const float t = TiltDegrees();
    if (x == g_offX && y == g_offY && z == g_offZ && tilt == t) return;
    SLog("overlay: remember %s [%s] = (%.4f, %.4f, %.4f) tilt %.4f\n",
         car, mode, (double)g_offX, (double)g_offY, (double)g_offZ, (double)t);
    ScannerSettingsSet(car, mode, g_offX, g_offY, g_offZ, t);
}

// Store the current slider values under the camera that is on screen.
static void RememberCar(const char* car)
{
    RememberCamera(car, ScannerActiveMode());
}

// Restore the slider values remembered for `car`. False if there is no entry.
static bool RestoreCarOffsets(const char* car, const char* mode)
{
    if (!car || !car[0] || !mode || !mode[0]) return false;
    float x = 0.0f, y = 0.0f, z = 0.0f, tilt = 0.0f;
    // Resume from the last SAVED (non-zero) slider state when one exists: the
    // live entry may have been temporarily zeroed (ZERO, or a slider dragged
    // to 0) and must not turn a saved edit into an inherited zero. Fall back
    // to the live entry for rows without a saved snapshot (legacy files).
    bool got = ScannerSettingsSavedGet(car, mode, &x, &y, &z, &tilt);
    if (!got)
        got = ScannerSettingsGet(car, mode, &x, &y, &z, &tilt);
    if (!got || (x == 0.0f && y == 0.0f && z == 0.0f && tilt == 0.0f))
    {
        SLog("overlay: RestoreCarOffsets(%s, %s) - NO ENTRY\n", car, mode);
        return false;
    }
    SLog("overlay: RestoreCarOffsets(%s, %s) - entry (%.4f, %.4f, %.4f) tilt %.4f\n",
         car, mode, (double)x, (double)y, (double)z, (double)tilt);
    g_offX = x;
    g_offY = y;
    g_offZ = z;
    g_offT = tilt / 15.0f;     // the slider is -2..+2, the label is degrees
    return true;
}

static void ForgetCar(const char* car)
{
    if (!car || !car[0]) return;
    if (strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0) return;
    const char* mode = ScannerActiveMode();
    if (!mode || !mode[0]) return;
    ScannerSettingsForget(car, mode);
}



static void RefreshBakedFromXml(const char* car, const char* mode)
{
    if (!car || !car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0 ||
        !mode || !mode[0])
    {
        if (car && car[0] && mode && mode[0])
            ScannerSettingsBakedSet(car, mode, 0.0f, 0.0f, 0.0f, 0.0f);
        return;
    }

    std::string dir = GameFolderPath();
    if (dir.empty()) return;

    char loose[MAX_PATH];
    snprintf(loose, sizeof(loose), "%s\\mediapc\\Cars\\%s\\Locators.xml", dir.c_str(), car);

    // 1) the baked XML = the game's own contribution to THIS camera's offset
    bool ok = false;
    std::string xml = ReadFileText(loose, &ok);
    float bakedX = 0.0f, bakedY = 0.0f, bakedZ = 0.0f;
    bool haveBaked = false;
    const char* locs[4] = {0};
    const int nLoc = ModeLocatorsOf(mode, locs, 4);
    if (ok && nLoc > 0)
    {
        float cur[3] = {0.0f, 0.0f, 0.0f};
        float stock[3] = {0.0f, 0.0f, 0.0f};
        if (ReadLocatorPos(xml, locs[0], cur) && ScannerStockLocator(car, locs[0], stock))
        {
            bakedX = cur[0] - stock[0];
            bakedY = cur[1] - stock[1];
            bakedZ = cur[2] - stock[2];
            haveBaked = true;
        }
    }
    // Deliberately NOT overwriting the settings baked record from the loose
    // XML here: the loose file no longer tracks live state (no bind-time
    // rebase), so its delta is only the last APPLY's bake or stock. The
    // settings record (loaded from the per-car file / last APPLY) is the
    // reference the bind capture compares the loose delta against.

    // 2) the sliders = the remembered values of THIS camera. BUT: if the XML
    //    override was edited OUTSIDE this tool it is the authoritative
    //    default - adopt it and reset the memory so the user's hand-edited
    //    camera position survives the next detection. A delta that matches
    //    our own last APPLY bake is NOT an edit, so keep the memory.
    const float kTol = 0.001f;   // 1 mm
    float bakeX = 0.0f, bakeY = 0.0f, bakeZ = 0.0f;
    bool toolBake = LookupLastBake(car, mode, &bakeX, &bakeY, &bakeZ) &&
                    haveBaked &&
                    fabsf(bakedX - bakeX) < 1e-3f &&
                    fabsf(bakedY - bakeY) < 1e-3f &&
                    fabsf(bakedZ - bakeZ) < 1e-3f;
    // Sliders always come from the per-(car, camera-mode) remembered offsets,
    // NEVER from the XML baked value. Cockpit and Dash share the same locator
    // (carLocator_seatCamLF/RF), so a baked value written by one view shows up
    // in the other - copying it into the slider made an untouched Cockpit read
    // Dash's value (e.g. -0.071). The XML is the game's own data; our user
    // offsets live only in the per-car fh6camtool_car_<car>.txt files, keyed by car + mode.
    if (!RestoreCarOffsets(car, mode))
    {
        g_offX = 0.0f; g_offY = 0.0f; g_offZ = 0.0f; g_offT = 0.0f;
        SLog("overlay: car %s [%s] - no saved entry - sliders at 0\n", car, mode);
    }
    PushOffsetsToCam();
    // Only call it "resumed" when there is actually an edit. Stored entries
    // that are all zero are not edits and must not look like one.
    const bool anyEdit = fabsf(g_offX) >= 1e-4f || fabsf(g_offY) >= 1e-4f ||
                         fabsf(g_offZ) >= 1e-4f || fabsf(g_offT) >= 1e-4f;
    if (anyEdit)
        SLog("overlay: car %s [%s] - sliders resumed to (%.3f, %.3f, %.3f) tilt %.1f\n",
                   car, mode, (double)g_offX, (double)g_offY, (double)g_offZ, (double)TiltDegrees());
    else
        SLog("overlay: car %s [%s] - no saved edits\n", car, mode);
}

// ---------------------------------------------------------------------------
// Game window tracking (in-process: the game IS this process)
// ---------------------------------------------------------------------------
// The game render window is the big visible top-level window that belongs to
// this process. The panel is 292px tall so it can never match the >=300px
// size filter; our own HWND is skipped as well.
static DWORD FindGamePid()
{
    return GetCurrentProcessId();
}

struct WinSearch { DWORD pid; HWND hwnd; };
static bool IsClassAllowed(const wchar_t* cls)
{
    // ForzaFullscreenShadeWindow is an internal fullscreen shade window, not the
    // real render window ÃƒÆ’Ã†â€™Ãƒâ€ Ã¢â‚¬â„¢ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â‚¬Å¡Ã‚Â¬Ãƒâ€¦Ã‚Â¡ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã†â€™Ãƒâ€šÃ‚Â¢ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã…Â¡Ãƒâ€šÃ‚Â¬ÃƒÆ’Ã¢â‚¬Å¡Ãƒâ€šÃ‚Â skip it. Everything else visible with a sane size is fine.
    return _wcsicmp(cls, L"ForzaFullscreenShadeWindow") != 0;
}
static BOOL CALLBACK EnumWindowsCb(HWND hwnd, LPARAM lp)
{
    WinSearch* s = (WinSearch*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != s->pid) return TRUE;
    if (hwnd == g_panel) return TRUE;   // never the game window
    if (!IsWindowVisible(hwnd)) return TRUE;
    if (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) return TRUE;
    wchar_t clsName[128] = {};
    GetClassNameW(hwnd, clsName, 128);
    if (!IsClassAllowed(clsName)) return TRUE;
    RECT rc{};
    if (GetWindowRect(hwnd, &rc) && (rc.right - rc.left) >= 300 && (rc.bottom - rc.top) >= 300)
    {
        s->hwnd = hwnd;
        return FALSE;
    }
    return TRUE;
}

static HWND FindGameWindow()
{
    DWORD pid = FindGamePid();
    if (!pid) return nullptr;
    WinSearch s{};
    s.pid = pid;
    EnumWindows(EnumWindowsCb, (LPARAM)&s);
    return s.hwnd;
}

// Scale helper used by the panel layout (must precede PositionPanel).
static int   g_dpi = 96;
static int S(int v) { return (int)((v * g_dpi + 48) / 96); }

// Layout (logical, scaled)
static const int kRowY[4]      = { 64, 106, 148, 190 };
static const int kTrackX       = 56;
static const int kTrackW       = 196;
static const int kValueX       = 258;
static const int kButtonY      = 232;
static const int kButtonW      = 54;
static const int kButtonX0     = 13;
static const int kButtonGap    = 7;

static void PositionPanel()
{
    if (!g_panel) return;

    // Find (or re-find) the game window.
    if (!g_gameHwnd || !IsWindow(g_gameHwnd) || !IsWindowVisible(g_gameHwnd))
        g_gameHwnd = FindGameWindow();

    RECT rc{};
    int W = S(320), H = S(292);
    UINT flags = SWP_NOACTIVATE;
    if (g_overlayOn) flags |= SWP_SHOWWINDOW; else flags |= SWP_HIDEWINDOW;

    // Cache the last applied placement: the watchdog calls this every 2nd
    // tick (~32 ms). Issuing SetWindowPos unconditionally on a layered
    // topmost window forced DWM z-order/position work 30x/s for the whole
    // session (watchdog thread measured ~30% of a core). Only call Win32
    // when something actually changed.
    struct PanelPlacement { HWND after; int x, y, w, h; UINT flags; bool valid; bool topmost; };
    static PanelPlacement s_placed = { nullptr, 0, 0, 0, 0, 0, false, false };

    // Hidden by the user (INSERT/F2): make sure the window is hidden once and
    // then skip all placement/foreground work until it is shown again.
    if (!g_overlayOn)
    {
        if (!s_placed.valid || (s_placed.flags & SWP_HIDEWINDOW) == 0)
        {
            SetWindowPos(g_panel, HWND_NOTOPMOST, 0, 0, W, H,
                         SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_NOMOVE);
            s_placed = { HWND_NOTOPMOST, 0, 0, W, H,
                         SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_NOMOVE, true, false };
        }
        return;
    }

    // Game not visible / minimized -> hide.
    if (!g_gameHwnd || IsIconic(g_gameHwnd))
    {
        if (!s_placed.valid || s_placed.topmost ||
            s_placed.after != HWND_NOTOPMOST || (s_placed.flags & SWP_HIDEWINDOW) == 0)
        {
            SetWindowPos(g_panel, HWND_NOTOPMOST, 0, 0, W, H,
                         SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_NOMOVE);
            s_placed = { HWND_NOTOPMOST, 0, 0, W, H,
                         SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_NOMOVE, true, false };
        }
        return;
    }

    // The panel shares the GAME's z-order layer - it must never float over
    // unrelated windows. The fullscreen game window sits in the topmost
    // band while active (measured: a normal-band panel inserted after the
    // game lands UNDER it and is invisible), and drops to the normal band
    // when another app becomes foreground. So the panel toggles with it:
    //   game foreground  -> TOPMOST band, above the game (visible on it)
    //   other app fg     -> leave the topmost band ONCE, then insert after
    //                       the FOREGROUND window every tick. (Measured on
    //                       this system: that lands the panel directly
    //                       below the foreground window and above the game
    //                       - browser > panel > game - so the browser
    //                       covers the panel exactly where it overlaps it,
    //                       and the panel stays visible over the uncovered
    //                       game elsewhere. Inserting after the game window
    //                       instead lands the panel UNDER the game, and
    //                       inserting HWND_NOTOPMOST every tick puts the
    //                       panel at the top of the normal band,
    //                       leapfrogging the browser each tick.)
    // Making the game foreground again restores the panel above the game
    // within one watchdog tick (~32 ms).
    const HWND fg = GetForegroundWindow();
    GetWindowRect(g_gameHwnd, &rc);
    const int margin = 18;
    const int px = rc.right - W - margin, py = rc.top + margin;
    if (fg == g_gameHwnd)
    {
        const bool same = s_placed.valid && s_placed.topmost && s_placed.after == HWND_TOPMOST &&
                          s_placed.x == px && s_placed.y == py && s_placed.w == W && s_placed.h == H &&
                          s_placed.flags == flags;
        if (!same)
        {
            SetWindowPos(g_panel, HWND_TOPMOST, px, py, W, H, flags);
            s_placed = { HWND_TOPMOST, px, py, W, H, flags, true, true };
        }
    }
    else
    {
        const HWND after = fg ? fg : g_gameHwnd;
        const bool same = s_placed.valid && !s_placed.topmost && s_placed.after == after &&
                          s_placed.x == px && s_placed.y == py && s_placed.w == W && s_placed.h == H &&
                          s_placed.flags == flags;
        if (!same)
        {
            if (s_placed.topmost)
                SetWindowPos(g_panel, HWND_NOTOPMOST, 0, 0, W, H,
                             SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
            SetWindowPos(g_panel, after, px, py, W, H, flags);
            s_placed = { after, px, py, W, H, flags, true, false };
        }
    }
}

static HFONT g_fontTitle = nullptr, g_fontMono = nullptr, g_fontHint = nullptr, g_fontSmall = nullptr;

enum HoverZone { HZ_NONE, HZ_SLIDER0, HZ_SLIDER1, HZ_SLIDER2, HZ_SLIDER3,
                 HZ_ZERO, HZ_APPLY, HZ_LOAD, HZ_HIDE, HZ_RESET,
                 HZ_KNOB0, HZ_KNOB1, HZ_KNOB2, HZ_KNOB3 };
static int  g_dragAxis = -1;   // 0..3 while dragging a knob (3 = tilt)
static int  g_dragStartX = 0;     // mouse x at drag start (relative dragging)
static float g_dragStartVal = 0;  // slider value at drag start

// Value <-> track-x mapping
// Axes 0..2 (X/Y/Z) run -1..+1 metre; axis 3 (T, tilt) runs -2..+2 (x15 deg).
// In chase mode the ranges are metres / degrees to match the INI fields and
// the FOV slider runs -2..+2 across 20..110 degrees.
static float AxisMax(int axis)
{
    if (ChaseMode())
        return 4.0f;   // both chase cams: sliders run -4..+4
    return axis == 3 ? 2.0f : 1.0f;
}

static float TrackToValue(int x, int trackX, int trackW, float maxVal)
{
    if (trackW <= 0) return 0.0f;
    float ratio = (float)(x - trackX) / (float)trackW;
    if (ratio < 0.0f) ratio = 0.0f;
    if (ratio > 1.0f) ratio = 1.0f;
    return (ratio * 2.0f * maxVal) - maxVal;   // -maxVal..+maxVal
}
static int ValueToTrack(float v, int trackX, int trackW, float maxVal)
{
    float ratio = (v + maxVal) / (2.0f * maxVal);   // 0..1
    if (ratio < 0.0f) ratio = 0.0f;
    if (ratio > 1.0f) ratio = 1.0f;
    return trackX + (int)(ratio * (float)trackW);
}

// Signed offset readout formatting: "-0.250" / "+0.000"
static void FormatOffset(char* buf, size_t n, float v)
{
    snprintf(buf, n, "%s%.3f", v < 0.0f ? "-" : "+", (double)(v < 0.0f ? -v : v));
}

static bool IsInRect(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static HoverZone HitTest(int x, int y)
{
    // knobs first (they sit on top of the tracks)
    const int lastAxis = kTiltAvailable ? kAxisCount : kAxisCount - 1;
    for (int i = 0; i < lastAxis; i++)
    {
        int trackY = S(kRowY[i]) - S(6);
        int knobX = ValueToTrack(AxisValue(i),
                                  S(kTrackX), S(kTrackW), AxisMax(i));
        if (IsInRect(x, y, knobX - S(9), trackY + S(2), S(18), S(14))) return (HoverZone)(HZ_KNOB0 + i);
    }
    // tracks
    for (int i = 0; i < lastAxis; i++)
    {
        int ty = S(kRowY[i]) - S(4);
        if (IsInRect(x, y, S(kTrackX), ty, S(kTrackW), S(18))) return (HoverZone)(HZ_SLIDER0 + i);
    }
    // buttons: APPLY (green) / LOAD (blue) / ZERO (amber) / HIDE (outline) / RESET (crimson)
    int by = S(kButtonY);
    int zw = S(kButtonW);
    int ax = S(kButtonX0);
    int lx = S(kButtonX0 + 1 * (kButtonW + kButtonGap));
    int zx = S(kButtonX0 + 2 * (kButtonW + kButtonGap));
    int hx = S(kButtonX0 + 3 * (kButtonW + kButtonGap));
    int rx = S(kButtonX0 + 4 * (kButtonW + kButtonGap));
    if (IsInRect(x, y, ax, by, zw, S(30))) return HZ_APPLY;
    if (IsInRect(x, y, lx, by, zw, S(30))) return HZ_LOAD;
    if (IsInRect(x, y, zx, by, zw, S(30))) return HZ_ZERO;
    if (IsInRect(x, y, hx, by, zw, S(30))) return HZ_HIDE;
    if (IsInRect(x, y, rx, by, zw, S(30))) return HZ_RESET;
    return HZ_NONE;
}

// Paint: background + everything the panel draws.
static void DrawPanel(HDC hdc, int W, int H)
{
    // background
    HBRUSH bgBrush = CreateSolidBrush(RGB(24, 24, 30));
    RECT bg = { 0, 0, W, H };
    FillRect(hdc, &bg, bgBrush);
    DeleteObject(bgBrush);
    // left accent ribbon
    HBRUSH accentBrush = CreateSolidBrush(RGB(255, 103, 0));
    RECT ribbon = { 0, S(10), S(4), H - S(10) };
    FillRect(hdc, &ribbon, accentBrush);
    DeleteObject(accentBrush);

    // header: "FH6 CAM TOOL" left, live badge right
    SetBkMode(hdc, TRANSPARENT);
    HFONT oldFont = (HFONT)SelectObject(hdc, g_fontTitle);
    SetTextColor(hdc, RGB(255, 176, 0));
    RECT h = { S(16), S(8), W - S(150), S(30) };
    DrawTextA(hdc, "FH6 CAM TOOL", -1, &h, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, oldFont);

    // Live badge, right-aligned in header. Camera mode can oscillate for a few
    // frames during view swaps (chase obj +0x48 briefly clears), and getting
    // into a car can take seconds of loading, which made the badge flash
    // LIVE/ERROR. Hysteresis: LIVE if the tool still has its targets - a
    // known chase config object pair, an editable camera, or a chase mode -
    // and ERROR only after 2 s of none of those.
    static DWORD s_lastCameraSeen = 0;
    bool camChase = ChaseMode();
    bool camEditable = ScannerCamEditable();
    bool camMode = (g_mode == MODE_CHASE_HIGH || g_mode == MODE_CHASE_LOW);
    bool camCfg = (s_cfgObj[0] != 0 && s_cfgObj[1] != 0);
    {
        if (camChase || camEditable || camMode || camCfg) s_lastCameraSeen = GetTickCount();
    }
    DWORD silenceMs = GetTickCount() - s_lastCameraSeen;
    bool live = silenceMs < 2000;
    // Log badge flips only (paint runs often, flips are rare) with the reason.
    {
        static int s_lastLive = -1;
        if ((int)live != s_lastLive)
        {
            SLog("badge: %s (chase=%d editable=%d mode=%d cfgPair=%d silence=%lums)\n",
                 live ? "LIVE" : "ERROR", camChase ? 1 : 0, camEditable ? 1 : 0,
                 camMode ? 1 : 0, camCfg ? 1 : 0, (unsigned long)silenceMs);
            s_lastLive = (int)live;
        }
    }
    HBRUSH dotBrush = CreateSolidBrush(live ? RGB(50, 220, 90) : RGB(220, 70, 70));
    HPEN dotPen = CreatePen(PS_SOLID, 1, live ? RGB(80, 255, 130) : RGB(255, 90, 90));
    HPEN oldDotPen = (HPEN)SelectObject(hdc, dotPen);
    int sq = S(7);
    int dot_cy = S(19);
    Ellipse(hdc, W - S(96), dot_cy - sq, W - S(96) + sq * 2, dot_cy + sq);
    SelectObject(hdc, oldDotPen);
    DeleteObject(dotPen);
    DeleteObject(dotBrush);
    HFONT fOldSm = (HFONT)SelectObject(hdc, g_fontSmall);
    SetTextColor(hdc, live ? RGB(90, 230, 130) : RGB(255, 90, 90));
    RECT badgeRect = { W - S(82), S(8), W - S(16), S(30) };
    DrawTextA(hdc, live ? "LIVE" : "ERROR", -1, &badgeRect,
              DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, fOldSm);

    // which camera is being edited - the settings belong to it alone
    {
        char camBuf[64];
        const char* activeMode = ChaseMode() ? nullptr : ScannerActiveMode();
        if (ChaseMode())
            snprintf(camBuf, sizeof(camBuf), "CAMERA: CHASE %s",
                     g_mode == MODE_CHASE_HIGH ? "HIGH" : "LOW");
        else if (activeMode && activeMode[0]) snprintf(camBuf, sizeof(camBuf), "CAMERA: %s",
                                                   strcmp(activeMode, "BumperHigh") == 0 ? "Bumper" : activeMode);
        else                                 snprintf(camBuf, sizeof(camBuf), "CAMERA: -");
        HFONT fOldC = (HFONT)SelectObject(hdc, g_fontSmall);
        SetTextColor(hdc, (ChaseMode() || (activeMode && activeMode[0])) ? RGB(255, 176, 0) : RGB(120, 120, 128));
        RECT camRect = { S(16), S(36), W - S(16), S(58) };
        DrawTextA(hdc, camBuf, -1, &camRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, fOldC);
    }


    // divider
    HPEN divPen = CreatePen(PS_SOLID, 1, RGB(60, 60, 66));
    HPEN oldPen = (HPEN)SelectObject(hdc, divPen);
    MoveToEx(hdc, S(16), S(34), nullptr);
    LineTo(hdc, W - S(16), S(34));
    SelectObject(hdc, oldPen);
    DeleteObject(divPen);

    // four slider rows: label + track + knob + value
    const char* axisLabel[4] = { "X", "Y", "Z", "T" };
    float curVal[4] = { AxisValue(0), AxisValue(1), AxisValue(2), AxisValue(3) };
    bool locked = ChaseMode() ? false : !ScannerCamEditable();   // chase offsets are global, no car needed
    for (int i = 0; i < kAxisCount; i++)
    {
        // In chase mode Y is the direct vertical-translation slider (X/Y swapped).
        bool disabled = (i == 3 && !kTiltAvailable);
        int rowY = S(kRowY[i]);
        int trackX = S(kTrackX), trackW = S(kTrackW);
        int trackH = S(5);
        int trackY = rowY + S(8);

        // axis letter badge
        HBRUSH badgeBrush = CreateSolidBrush(disabled ? RGB(40, 40, 44)
                                        : (locked ? RGB(44, 38, 30) : RGB(58, 40, 24)));
        RECT badge = { S(16), rowY, S(40), rowY + S(22) };
        FillRect(hdc, &badge, badgeBrush);
        DeleteObject(badgeBrush);
        HFONT fOld = (HFONT)SelectObject(hdc, g_fontMono);
        SetTextColor(hdc, disabled ? RGB(120, 120, 128)
                                   : (locked ? RGB(150, 120, 60) : RGB(255, 176, 0)));
        RECT letterRect = badge;
        DrawTextA(hdc, axisLabel[i], -1, &letterRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

        // value readout, right side
        char valBuf[32];
        if (disabled) {
            snprintf(valBuf, sizeof(valBuf), "n/a");
        } else if (i == 3) {
            // T tilts the camera up/down in BOTH driver and chase views.
            float d = ChaseMode() ? g_chaseTilt[ChaseSel()] : TiltDegrees();
            snprintf(valBuf, sizeof(valBuf), "%s%.0f deg", d < 0.0f ? "-" : "+",
                     (double)(d < 0.0f ? -d : d));
        } else {
            // Both driver and chase readouts are deltas from their zero/stock
            // point, so a stock chase camera shows +0.000 on X/Y/Z.
            FormatOffset(valBuf, sizeof(valBuf), curVal[i]);
        }
        SetTextColor(hdc, disabled ? RGB(120, 120, 128)
                                   : (locked ? RGB(105, 105, 112) : RGB(210, 210, 220)));
        RECT valRect = { S(kValueX), rowY, W - S(10), rowY + S(22) };
        DrawTextA(hdc, valBuf, -1, &valRect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, fOld);

        // track background
        HBRUSH trackBrush = CreateSolidBrush(disabled ? RGB(34, 34, 38)
                                       : (locked ? RGB(34, 34, 38) : RGB(42, 42, 48)));
        RECT track = { trackX, trackY, trackX + trackW, trackY + trackH };
        FillRect(hdc, &track, trackBrush);
        DeleteObject(trackBrush);

        if (!disabled)
        {
            // filled portion from center (value zero) to knob position
            int zeroX = ValueToTrack(0.0f, trackX, trackW, AxisMax(i));
            int knobX = ValueToTrack(curVal[i], trackX, trackW, AxisMax(i));
            int fillL = zeroX < knobX ? zeroX : knobX;
            int fillR = zeroX > knobX ? zeroX : knobX;
            HBRUSH fillBrush = CreateSolidBrush(locked ? RGB(120, 95, 45) : RGB(255, 176, 0));
            RECT fillRect = { fillL, trackY, fillR, trackY + trackH };
            FillRect(hdc, &fillRect, fillBrush);
            DeleteObject(fillBrush);

            // knob
            HBRUSH knobBrush = CreateSolidBrush(locked ? RGB(120, 95, 45) : RGB(255, 176, 0));
            HPEN knobPen = CreatePen(PS_SOLID, S(2),
                                     locked ? RGB(150, 125, 80) : RGB(255, 220, 150));
            HPEN oldPen2 = (HPEN)SelectObject(hdc, knobPen);
            int knobR = S(7);
            int knobCY = trackY + trackH / 2;
            Ellipse(hdc, knobX - knobR, knobCY - knobR, knobX + knobR, knobCY + knobR);
            SelectObject(hdc, oldPen2);
            DeleteObject(knobPen);
            DeleteObject(knobBrush);
        }
    }

    // buttons: APPLY (green) / LOAD (blue) / ZERO (amber) / HIDE (outline) / RESET (crimson) / CHASE (violet)
    int btnY = S(kButtonY), btnH = S(30), btnW = S(kButtonW);
    bool resetArmed = (GetTickCount() < g_resetArmedUntil);
    int bx0 = S(kButtonX0), bx1 = S(kButtonX0 + 1 * (kButtonW + kButtonGap)),
        bx2 = S(kButtonX0 + 2 * (kButtonW + kButtonGap)),
        bx3 = S(kButtonX0 + 3 * (kButtonW + kButtonGap)), bx4 = S(kButtonX0 + 4 * (kButtonW + kButtonGap));
    HBRUSH applyBrush = CreateSolidBrush(RGB(74, 168, 110));
    RECT btnA = { bx0, btnY, bx0 + btnW, btnY + btnH };
    FillRect(hdc, &btnA, applyBrush);
    DeleteObject(applyBrush);
    HBRUSH loadBrush = CreateSolidBrush(RGB(76, 122, 214));
    RECT btnL = { bx1, btnY, bx1 + btnW, btnY + btnH };
    FillRect(hdc, &btnL, loadBrush);
    DeleteObject(loadBrush);
    HBRUSH zeroBrush = CreateSolidBrush(RGB(255, 176, 0));
    RECT btnZ = { bx2, btnY, bx2 + btnW, btnY + btnH };
    FillRect(hdc, &btnZ, zeroBrush);
    DeleteObject(zeroBrush);
    HPEN btnPen = CreatePen(PS_SOLID, S(1), RGB(120, 120, 128));
    HPEN oldPen3 = (HPEN)SelectObject(hdc, btnPen);
    HBRUSH nullBrush = (HBRUSH)GetStockObject(NULL_BRUSH);
    SelectObject(hdc, nullBrush);
    Rectangle(hdc, bx3, btnY, bx3 + btnW, btnY + btnH);
    SelectObject(hdc, oldPen3);
    DeleteObject(btnPen);
    HBRUSH resetBrush = CreateSolidBrush(resetArmed ? RGB(255, 140, 60) : RGB(190, 70, 70));
    RECT btnR = { bx4, btnY, bx4 + btnW, btnY + btnH };
    FillRect(hdc, &btnR, resetBrush);
    DeleteObject(resetBrush);
    HFONT fOld2 = (HFONT)SelectObject(hdc, g_fontMono);
    SetTextColor(hdc, RGB(255, 255, 255));
    RECT aRect = { bx0, btnY, bx0 + btnW, btnY + btnH };
    DrawTextA(hdc, "APPLY", -1, &aRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    RECT lRect = { bx1, btnY, bx1 + btnW, btnY + btnH };
    DrawTextA(hdc, "LOAD", -1, &lRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SetTextColor(hdc, RGB(24, 24, 30));
    RECT zRect = { bx2, btnY, bx2 + btnW, btnY + btnH };
    DrawTextA(hdc, "ZERO", -1, &zRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SetTextColor(hdc, RGB(210, 210, 220));
    RECT hRect = { bx3, btnY, bx3 + btnW, btnY + btnH };
    DrawTextA(hdc, "HIDE", -1, &hRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SetTextColor(hdc, RGB(255, 255, 255));
    RECT rRect = { bx4, btnY, bx4 + btnW, btnY + btnH };
    DrawTextA(hdc, "RESET", -1, &rRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, fOld2);

    // footer: detected car on the left, key hint (or a transient status) on the right
    bool statusActive = (GetTickCount() < g_statusUntil);
    bool resetArmedNow = (GetTickCount() < g_resetArmedUntil);
    HFONT fOld3 = (HFONT)SelectObject(hdc, g_fontHint);
    // Detected car on the left. A "?" suffix marks a name that came out of a
    // tie-break (several cars share that anchor X) - treat it as a guess.
    RECT carRect = { S(16), H - S(16), S(180), H };
    bool certain  = ScannerCarCertain();
    const char* carText = ScannerCar();
    // In a chase view no cockpit camera composes, so ScannerCar() reports
    // LOADING even though the car was already identified. Use the cached
    // confirmed file name so the footer matches the driver views.
    static char chaseCarBuf[64];
    if (ChaseMode() && (strcmp(carText, "LOADING") == 0 || strcmp(carText, "GARAGE") == 0))
    {
        const char* id = ScannerCarId();
        if (!id || !id[0] || strcmp(id, "?") == 0) id = ScannerBindCar();
        if (!id || !id[0] || strcmp(id, "?") == 0) id = ScannerLastCar();
        if (id && id[0] && strcmp(id, "?") != 0)
        {
            strncpy_s(chaseCarBuf, sizeof(chaseCarBuf), id, _TRUNCATE);
            carText = chaseCarBuf;
        }
    }
    bool isMenu    = (strcmp(carText, "LOADING") == 0 || strcmp(carText, "GARAGE") == 0);
    bool isUnknown = (strcmp(carText, "(unknown)") == 0);
    char carBuf[128];
    // Show the car id (which is also the chase-save file name suffix) so the
    // user knows exactly which fh6camtool_chase_<id>.txt to edit or delete.
    // In chase, prefer the id the chase camera itself reported - it is the id
    // used for the per-car files and cannot be "unknown" while a chase camera
    // is identified.
    const char* chaseId = nullptr;
    if (ChaseMode()) chaseId = s_chaseCarId[0] ? s_chaseCarId : ScannerCarId();
    bool chaseIdOk = chaseId && chaseId[0] && strcmp(chaseId, "?") != 0 &&
                     strcmp(chaseId, "(unknown)") != 0;
    if (chaseIdOk)
        snprintf(carBuf, sizeof(carBuf), "%s", chaseId);
    else if (certain || isMenu || isUnknown)
        snprintf(carBuf, sizeof(carBuf), "%s", carText);
    else
        snprintf(carBuf, sizeof(carBuf), "%s ?", carText);   // tie-break guess

    // Log footer changes only (paint runs often, the text rarely changes) so a
    // remote report can tell exactly what the overlay showed and when.
    {
        static char s_loggedFooter[128] = {0};
        if (strcmp(carBuf, s_loggedFooter) != 0)
        {
            SLog("footer: '%s' (certain=%d chase=%d chaseId=%s scannerId=%s)\n",
                 carBuf, certain ? 1 : 0, ChaseMode() ? 1 : 0,
                 chaseId ? chaseId : "-", ScannerCarId());
            strncpy_s(s_loggedFooter, sizeof(s_loggedFooter), carBuf, _TRUNCATE);
        }
    }
    SetTextColor(hdc, isMenu    ? RGB(120, 140, 175)
                 : (isUnknown ? RGB(255, 190, 90)
                              : (certain ? RGB(110, 110, 118) : RGB(255, 190, 90))));
    DrawTextA(hdc, carBuf, -1, &carRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    SetTextColor(hdc, resetArmedNow ? RGB(255, 105, 95)
                    : (statusActive ? (g_statusError ? RGB(255, 80, 70) : RGB(255, 210, 90))
                                    : RGB(110, 110, 118)));
    RECT fRect = { S(150), H - S(16), W - S(16), H };
    DrawTextA(hdc, resetArmedNow ? "Are you sure?"
                  : (statusActive ? g_statusMsg : "INSERT / F2 to toggle"),
              -1, &fRect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, fOld3);

    // centre-panel toast (verdict + reason)
    if (GetTickCount() < g_flashUntil)
    {
        const bool hasWhy = g_flashWhy[0] != 0;
        const int halfH = hasWhy ? S(26) : S(15);
        RECT toast = { S(30), H / 2 - halfH, W - S(30), H / 2 + halfH };
        HBRUSH tb = CreateSolidBrush(RGB(18, 18, 24));
        FillRect(hdc, &toast, tb);
        DeleteObject(tb);
        COLORREF accent = g_flashOk ? RGB(80, 220, 130) : RGB(255, 92, 82);
        HPEN tp = CreatePen(PS_SOLID, S(2), accent);
        HPEN oPen = (HPEN)SelectObject(hdc, tp);
        HBRUSH nb = (HBRUSH)GetStockObject(NULL_BRUSH);
        SelectObject(hdc, nb);
        Rectangle(hdc, toast.left, toast.top, toast.right, toast.bottom);
        SelectObject(hdc, oPen);
        DeleteObject(tp);
        RECT bigRect = { toast.left, toast.top + S(1), toast.right, toast.top + S(27) };
        HFONT fOldT = (HFONT)SelectObject(hdc, g_fontTitle);
        SetTextColor(hdc, g_flashOk ? RGB(120, 235, 155) : RGB(255, 125, 115));
        DrawTextA(hdc, g_flashMsg, -1, &bigRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, fOldT);
        if (hasWhy)
        {
            RECT whyRect = { toast.left, toast.top + S(25), toast.right, toast.bottom - S(1) };
            HFONT fOldW = (HFONT)SelectObject(hdc, g_fontHint);
            SetTextColor(hdc, RGB(200, 196, 170));
            DrawTextA(hdc, g_flashWhy, -1, &whyRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(hdc, fOldW);
        }
    }
}

// Toggle the panel with either toggle key on its own: INSERT or F2 (Home and
// F10 were removed - they clash with other overlays).
static const int kToggleKeys[] = { VK_INSERT, VK_F2 };
static constexpr int kToggleKeyCount = sizeof(kToggleKeys) / sizeof(kToggleKeys[0]);

// Commit a newly identified chase-camera car: load its saved slider values,
// seed both variants' baselines and re-anchor the writer on this car's live
// rest. Called from the car-change poll and, synchronously, from the variant
// activation edge: the first chase frame must already carry the incoming
// car's values, otherwise the edit lands ~50 ms later as a visible hop while
// the view renders at the game's rest. `cv` is the active chase variant
// (1 or 2) at the time of the call.
static void ChaseCommitCarChange(const char* carId, int cv)
{
    // If the base table was already found from a driver-camera compose and
    // primed with this car's saved chase values, KEEP it: the game's first
    // chase activation already loaded the edited Low/High entries. Otherwise
    // forget the previous car's table location before touching the new car's
    // baselines (the game may have freed/reused that allocation, and a
    // background scan started for the old car must not be accepted).
    const bool keepTable = s_tablePrimedChase && s_baseTable != 0 &&
        s_tablePrimedCar[0] && _stricmp(carId, s_tablePrimedCar) == 0;
    if (!keepTable)
    {
        InterlockedIncrement(&s_tableGen);
        s_baseTable = 0;
        s_tableSyncAt = 0;
        s_baseTableOwnerCar[0] = 0;
        ScannerClearDriverBaseTable();
        s_tableStockKnown[0] = s_tableStockKnown[1] = false;
        s_tableHadValue[0] = s_tableHadValue[1] = false;
        InterlockedExchange(&s_tableScanReq, 0);
        s_tablePrimedChase = false;
        s_tablePrimedCar[0] = 0;
    }
    else
    {
        InterlockedExchange(&s_tableScanReq, 0);
    }
    // Capture the active variant's live rest BEFORE the
    // outgoing deltas are zeroed. The game writes the new
    // car's per-car rest into the chase fields on swap;
    // config-block stock is NOT that rest (measured Low
    // config 0.06988/-0.35/0.06988 vs live
    // 0.08648/-0.15/-0.30352), so seeding the writer from
    // config stock put the camera ~0.37 off in T after
    // every car change. If the field still holds our last
    // write (rest + old delta), recover the rest.
    float rebY[2] = {0,0}, rebZ[2] = {0,0}, rebT[2] = {0,0};
    bool  rebOk[2] = {false,false};
    {
        const int act = cv ? cv - 1 : -1;
        if (act >= 0 && s_cfgObj[act] &&
            ChaseObjectValid(s_cfgObj[act], act == 0 ? "FollowLow" : "FollowHigh"))
        {
            float ly = 0, lz = 0, lt = 0;
            if (ChaseRead((void*)(s_cfgObj[act] + kChaseFldY), &ly, sizeof(ly)) &&
                ChaseRead((void*)(s_cfgObj[act] + kChaseFldZ), &lz, sizeof(lz)) &&
                ChaseRead((void*)(s_cfgObj[act] + kChaseFldT), &lt, sizeof(lt)) &&
                std::isfinite(ly) && std::isfinite(lz) && std::isfinite(lt) &&
                fabsf(ly) < 100.0f && fabsf(lz) < 100.0f && fabsf(lt) < 100.0f)
            {
                const bool heldY = fabsf(ly - s_lastWY[act]) < 1e-4f;
                const bool heldZ = fabsf(lz - s_lastWZ[act]) < 1e-4f;
                const bool heldT = fabsf(lt - s_lastWT[act]) < 1e-4f;
                rebY[act] = heldY ? ly - s_deltaY[act] : ly;
                rebZ[act] = heldZ ? lz - s_deltaZ[act] : lz;
                rebT[act] = heldT ? lt - s_deltaT[act] : lt;
                rebOk[act] = true;
            }
        }
    }
    char prevCar[64] = {0};
    strcpy_s(prevCar, sizeof(prevCar), s_lastCarFromCam);
    s_pendingCar[0] = 0;
    strcpy_s(s_lastCarFromCam, sizeof(s_lastCarFromCam), carId);
    // The chase file path follows the CHASE camera's id,
    // not the scanner's (possibly different) pretty name.
    strcpy_s(s_chaseCarId, sizeof(s_chaseCarId), carId);
    SLog("car change: %s -> %s\n", prevCar[0] ? prevCar : "(none)", carId);
    ScannerSetCarFromToken(carId);
    ScannerCameraCarActive(true);   // chase camera car id is authoritative
    // Undo our held edits on the outgoing car FIRST, so the
    // game persists (and we later capture) stock values,
    // not our last slider positions.
    for (int si = 0; si < 2; si++)
    {
        // Invalidate the adopted compose-writer base: the
        // outgoing car's fields must never be adopted as
        // the new car's base. Writes stay gated until the
        // new baseline is captured (below / live fallback).
        s_baseValidW[si][0] = s_baseValidW[si][1] = s_baseValidW[si][2] = false;
        s_deltaY[si] = s_deltaZ[si] = s_deltaT[si] = 0.0f;
    }
    // Drop the old car's baseline before loading this car's
    // saved values. The saved file also carries the stock
    // baseline those values were measured against; loading
    // it restores baselineValid, so only variants without a
    // saved baseline need a delayed capture.
    s_baselineValid[0] = s_baselineValid[1] = false;
    s_wantY[0] = s_wantZ[0] = s_wantT[0] = -1e30f;
    s_wantY[1] = s_wantZ[1] = s_wantT[1] = -1e30f;
    // Stop the microsecond hold immediately. Otherwise it
    // keeps writing the previous car's High/Low values
    // during the load, and the baseline capture reads those
    // as stock (camera sits high until a slider touch).
    s_edited[0] = s_edited[1] = false;
    // A car with no saved chase file must start at ZERO, not
    // inherit the previous car's sliders. Reset first, then
    // let a saved file override it.
    g_chaseVals[0] = kChaseStock[0];
    g_chaseVals[1] = kChaseStock[1];
    g_chaseTilt[0] = g_chaseTilt[1] = 0.0f;
    // No timed suspend: writes are event-gated instead -
    // wants are disarmed (-1e30 above), ChaseApplyCore and
    // the burst thread require a valid baseline for THIS
    // car, and the burst thread re-validates the config
    // object's vtable before every write. The live fields
    // therefore stay clean until the baseline capture
    // (config, or live on discovery) arms the writes.
    if (LoadChaseValues())
    {
        // Several shipped chase files hold exact stock
        // values; loading one is not a resume.
        bool chaseEdited = fabsf(g_chaseTilt[0]) >= 1e-4f ||
                           fabsf(g_chaseTilt[1]) >= 1e-4f;
        for (int si = 0; si < 2 && !chaseEdited; si++)
            chaseEdited = fabsf(g_chaseVals[si].rad - kChaseStock[si].rad) >= 1e-4f ||
                          fabsf(g_chaseVals[si].hgt - kChaseStock[si].hgt) >= 1e-4f ||
                          fabsf(g_chaseVals[si].tgt - kChaseStock[si].tgt) >= 1e-4f;
        if (chaseEdited)
            SLog("chase: resumed saved values for %s\n", carId);
        else
            SLog("chase: saved values for %s are stock - nothing resumed\n", carId);
    }
    // Deterministic baseline from the config block for both
    // variants; the live capture below is only a fallback,
    // taken the moment the object is ready (fields are
    // still clean because writes are gated on validity).
    for (int si = 0; si < 2; si++)
        if (!ChaseBaselineFromConfig(si)) s_baselineValid[si] = false;
    // Re-anchor the active variant onto its captured live
    // rest + the new car's saved delta. The other variant
    // gets a pending live rebase consumed on activation.
    for (int si = 0; si < 2; si++)
    {
        if (rebOk[si])
        {
            s_baseY[si] = rebY[si]; s_baseZ[si] = rebZ[si]; s_baseT[si] = rebT[si];
            s_stockY[si] = rebY[si]; s_stockZ[si] = rebZ[si]; s_stockT[si] = rebT[si];
            const bool hadTableStock = s_tableStockKnown[si];
            s_tableStockY[si] = rebY[si]; s_tableStockZ[si] = rebZ[si]; s_tableStockT[si] = rebT[si];
            if (!keepTable || !hadTableStock)
            {
                s_tableLastY[si] = rebY[si]; s_tableLastZ[si] = rebZ[si]; s_tableLastT[si] = rebT[si];
                InterlockedExchange(&s_tableScanReq, 1);
            }
            s_tableStockKnown[si] = true;
            ChaseApplyCore(si, s_cfgObj[si], true);
            s_lastWY[si] = s_baseY[si] + s_deltaY[si];
            s_lastWZ[si] = s_baseZ[si] + s_deltaZ[si];
            s_lastWT[si] = s_baseT[si] + s_deltaT[si];
            s_baseValidW[si][0] = s_baseValidW[si][1] = s_baseValidW[si][2] = true;
            s_wantY[si] = s_baseY[si] + s_deltaY[si];
            s_wantZ[si] = s_baseZ[si] + s_deltaZ[si];
            s_wantT[si] = s_baseT[si] + s_deltaT[si];
            s_rebaseLive[si] = false;
            SLog("chase: car-change rebase[%d] live rest=(%.5f,%.5f,%.5f) delta=(%.5f,%.5f,%.5f)\n",
                 si, (double)s_baseY[si], (double)s_baseZ[si], (double)s_baseT[si],
                 (double)s_deltaY[si], (double)s_deltaZ[si], (double)s_deltaT[si]);
        }
        else
        {
            s_rebaseLive[si] = true;
        }
    }
    s_carChangePending = false;
    SLog("chase camera car -> %s (%s)\n", carId,
         (s_baselineValid[0] && s_baselineValid[1]) ? "baseline from config" : "baseline pending live capture");
}

// Watchdog: replaces WM_TIMER with a plain thread so the panel refreshes no
// matter what the message queue is doing. Also re-applies the seat-cam offset
// every frame (~60fps) so the camera stays shifted and a slider returning to
// zero really restores the camera.
static volatile bool g_watchdogStop = false;
static DWORD WINAPI WatchdogThread(LPVOID)
{
    // Wake promptly so chase edits are re-asserted with minimal latency after
    // the game re-binds a camera (cuts the visible jump window). ABOVE_NORMAL,
    // not HIGHEST: this loop is UI polling and must never preempt the game's
    // render threads.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    int tick = 0;
    static bool latch[kToggleKeyCount] = {};
    while (!g_watchdogStop)
    {
        bool down[kToggleKeyCount];
        for (int k = 0; k < kToggleKeyCount; k++) down[k] = (GetAsyncKeyState(kToggleKeys[k]) & 0x8000) != 0;
        for (int k = 0; k < kToggleKeyCount; k++)
        {
            if (down[k] && !latch[k])
            {
                g_overlayOn = !g_overlayOn;
                SLog("toggle key %d -> overlay %s\n", kToggleKeys[k], g_overlayOn ? "shown" : "hidden");
                PositionPanel();
                if (g_panel && g_overlayOn) InvalidateRect(g_panel, nullptr, FALSE);
            }
            latch[k] = down[k];
        }

        // A car change AND a camera change both restore the remembered
        // offsets - of the camera that is on screen. The generation counters
        // are checked every frame so the new values replace the old ones as
        // soon as the change happens - not up to a second later, during which
        // the previous camera's offsets would land on the new camera.
        const uint32_t gen = ScannerCarGen();
        const uint32_t mgen = ScannerModeGen();
        // Driver cameras compose every frame in driver views; chase cameras
        // never do. Silence is the reliable chase signal (cold boot and
        // parked cars included). The slot vote, when available, only picks
        // which chase variant the badge names.
        {
            DWORD silence = 0;
            DWORD lastCompose = ScannerLastComposeTick();
            DWORD now = GetTickCount();
            if (lastCompose && now >= lastCompose) silence = now - lastCompose;

            // The active chase camera's config object carries a non-zero
            // pointer at +0x48 (the inactive one is zero, both zero in a
            // driver view). That is the authoritative LOW/HIGH signal.
            // No time-based bridge: a single transition frame where cv clears
            // is covered by "still no driver compose" (silence), and the
            // moment a driver camera composes we switch immediately - otherwise
            // the badge (and the offset restore below) would lag ~0.6 s.
            static int s_lastChaseVariant = 0;
            int cv = ChaseVariantFromObjects();

            // Refresh the cached chase config objects. They are reallocated on
            // camera rebinds (e.g. a Low->High switch gives the active variant
            // a fresh object); until the scan swaps the cached pointer, the
            // watchdog sees no active variant and the writer cannot apply the
            // car's chase edit. Poll fast for a short window around transition
            // edges instead of waiting for the fixed 2 s cadence, which left an
            // edited chase view unapplied for over 2 s on an ordinary switch.
            // The burst is bounded so menus/pauses (which also stop the driver
            // camera) do not keep the scanner busy.
            {
                static DWORD s_lastDiscoverReq = 0;
                static int   s_scanPrevCv = 0;
                static DWORD s_fastScanUntil = 0;
                static DWORD s_prevSilence = 0;
                if (cv != s_scanPrevCv)
                {
                    // Leaving an active chase variant: the incoming variant's
                    // object is usually a fresh allocation.
                    if (s_scanPrevCv != 0) s_fastScanUntil = now + 1500;
                    s_scanPrevCv = cv;
                }
                // Driver compose stopping (while no driver view appears) is the
                // first sign of entering a chase view. Arm on the edge only.
                if (silence > 120 && s_prevSilence <= 120 && cv == 0)
                    s_fastScanUntil = now + 1500;
                s_prevSilence = silence;
                const bool fast = cv == 0 && (LONG)(s_fastScanUntil - now) > 0 &&
                                  (s_cfgObj[0] || s_cfgObj[1]);
                const DWORD interval = fast ? 120 : 2000;
                if (g_chaseScanEvent && now - s_lastDiscoverReq >= interval)
                {
                    s_lastDiscoverReq = now;
                    SetEvent(g_chaseScanEvent);
                }
            }

            // Tell the filehook whether a chase camera is on screen, so it can
            // gate player-car detection (shader burst) to actual freeroom loads.
            FileHookSetChaseActive(cv != 0);

            // Variant activation edge - including transitions THROUGH driver
            // views (cv clears to 0 there, so a prev-active-variant check
            // inside `if (cv)` never re-fires for Low->Driver->Low cycles).
            // Seed the incoming variant's delta hold for the game's
            // spring transit (glide seeding below). The corridor/approach
            // criteria keep the activation translation out: without them
            // the hold adopts the translated field as its base and T
            // ratchets by (deltaT-deltaY) on every entry (measured Low
            // +0.22755, High +0.10102 per switch).
            {
                static int s_lastCvSeen = 0;
                if (cv != s_lastCvSeen)
                {
                    const int prevCv = s_lastCvSeen;
                    s_lastCvSeen = cv;
                    if (cv)
                    {
                        const int s = cv - 1;
                        // Never apply the loaded slider values when they belong
                        // to a different car than the chase camera is bound to:
                        // the car-change handler is about to load the right
                        // ones, and writing here first moved the camera toward
                        // the outgoing car's target and then back (visible
                        // jump, seen in the log as a target reversal within
                        // ~50 ms of activation).
                        char boundCar[64] = {0};
                        const bool haveBound = ReadChaseCameraCar(boundCar, sizeof(boundCar)) && boundCar[0];
                        // Commit the incoming car's saved values NOW when the
                        // id is trustworthy (first identification of the
                        // session, an id the driver anchor already resolved
                        // with certainty, or one that has been pending -
                        // stable - already). The car-change poll runs on its
                        // own cadence (150 ms), so without this the first
                        // chase frames render at the game's rest and the edit
                        // lands ~50 ms later as a visible hop.
                        if (haveBound && _stricmp(boundCar, s_lastCarFromCam) != 0)
                        {
                            const char* scanCar = ScannerCarId();
                            const bool anchorAgrees = scanCar && scanCar[0] &&
                                ScannerCarCertain() && _stricmp(scanCar, boundCar) == 0;
                            if (s_lastCarFromCam[0] == 0 || anchorAgrees ||
                                strcmp(boundCar, s_pendingCar) == 0)
                            {
                                SLog("chase: activation fast-commit %s -> %s\n",
                                     s_lastCarFromCam[0] ? s_lastCarFromCam : "(none)", boundCar);
                                ChaseCommitCarChange(boundCar, cv);
                            }
                        }
                        const bool staleValues = s_chaseCarId[0] && haveBound &&
                            _stricmp(boundCar, s_chaseCarId) != 0;
                        if (staleValues)
                        {
                            SLog("chase: activation hold[%d] deferred - sliders still belong to %s, camera is %s\n",
                                 s, s_chaseCarId, boundCar);
                            s_rebaseLive[s] = true;
                        }
                        else if (s_baselineValid[s])
                        {
                            // Snap-seed to config stock (see glide note at
                            // the s_baseValidW declarations): the live field
                            // at this point holds only the game's activation
                            // burst (transients/garbage), and seeding from
                            // it lands the variant at a random transient
                            // pose. Stock seeding also keeps the activation
                            // translation out of the base (the T ratchet).
                            // The edited-arrival snap is the internal
                            // transition system landing - inherent, same
                            // infeasibility as the driver-view flash.
                            if (s_cfgObj[s]) ChaseApplyCore(s, s_cfgObj[s], true);
                            // If we already found and patched the game's per-car
                            // camera base table, the base stays the ORIGINAL
                            // stock table value: the game will seed the live
                            // fields from the patched table entry, and our
                            // target is stock + delta (exactly that entry).
                            // Never re-adopt a transient live value here.
                            float liveY = 0, liveZ = 0, liveT = 0;
                            bool liveOk = s_cfgObj[s] &&
                                ChaseRead((void*)(s_cfgObj[s] + kChaseFldY), &liveY, sizeof(liveY)) &&
                                ChaseRead((void*)(s_cfgObj[s] + kChaseFldZ), &liveZ, sizeof(liveZ)) &&
                                ChaseRead((void*)(s_cfgObj[s] + kChaseFldT), &liveT, sizeof(liveT)) &&
                                std::isfinite(liveY) && std::isfinite(liveZ) && std::isfinite(liveT) &&
                                fabsf(liveY) < 100.0f && fabsf(liveZ) < 100.0f && fabsf(liveT) < 100.0f;
                            const bool useTable = s_baseTable != 0 && s_tableStockKnown[s];
                            if (useTable)
                            {
                                s_baseY[s] = s_tableStockY[s];
                                s_baseZ[s] = s_tableStockZ[s];
                                s_baseT[s] = s_tableStockT[s];
                                s_stockY[s] = s_tableStockY[s];
                                s_stockZ[s] = s_tableStockZ[s];
                                s_stockT[s] = s_tableStockT[s];
                                s_wantY[s] = s_baseY[s] + s_deltaY[s];
                                s_wantZ[s] = s_baseZ[s] + s_deltaZ[s];
                                s_wantT[s] = s_baseT[s] + s_deltaT[s];
                            }
                            else
                            {
                                // Rebase the hold onto the live value, not the
                                // config block: the game's per-car rest is the
                                // only truth (config-derived hgt/10 drifts per
                                // car and is what corrupted unedited High).
                                // If the field still holds OUR last held write
                                // (base+delta), the live value already includes
                                // delta. Using it raw as the new base and then
                                // writing base+delta again ratcheted the camera
                                // away from the car by delta on every entry
                                // (measured: High Y 0.94678 -> 1.03249 -> 1.11820,
                                // increment == deltaY). Recover the rest value
                                // by subtracting delta for fields that still hold
                                // our write; fields the game re-seeded use the
                                // game's value directly.
                                const bool heldY = liveOk && fabsf(liveY - s_lastWY[s]) < 1e-4f;
                                const bool heldZ = liveOk && fabsf(liveZ - s_lastWZ[s]) < 1e-4f;
                                const bool heldT = liveOk && fabsf(liveT - s_lastWT[s]) < 1e-4f;
                                s_baseY[s] = liveOk ? (heldY ? liveY - s_deltaY[s] : liveY) : s_stockY[s];
                                s_baseZ[s] = liveOk ? (heldZ ? liveZ - s_deltaZ[s] : liveZ) : s_stockZ[s];
                                s_baseT[s] = liveOk ? (heldT ? liveT - s_deltaT[s] : liveT) : s_stockT[s];
                                if (liveOk)
                                {
                                    // Remember this car's stock base values and
                                    // ask the background scanner to locate the
                                    // game's per-car camera base table.
                                    s_tableStockY[s] = s_baseY[s];
                                    s_tableStockZ[s] = s_baseZ[s];
                                    s_tableStockT[s] = s_baseT[s];
                                    s_tableLastY[s] = s_baseY[s];
                                    s_tableLastZ[s] = s_baseZ[s];
                                    s_tableLastT[s] = s_baseT[s];
                                    s_tableStockKnown[s] = true;
                                    InterlockedExchange(&s_tableScanReq, 1);
                                }
                            }
                            s_lastWY[s] = s_baseY[s] + s_deltaY[s];
                            s_lastWZ[s] = s_baseZ[s] + s_deltaZ[s];
                            s_lastWT[s] = s_baseT[s] + s_deltaT[s];
                            s_baseValidW[s][0] = s_baseValidW[s][1] = s_baseValidW[s][2] = true;
                            s_rebaseLive[s] = false;
                            const bool actEdited = fabsf(s_deltaY[s]) >= 1e-6f ||
                                                   fabsf(s_deltaZ[s]) >= 1e-6f ||
                                                   fabsf(s_deltaT[s]) >= 1e-6f;
                            SLog("chase: activation hold[%d] (cv %d->%d) base=%s live=(%.5f,%.5f,%.5f) delta=(%.5f,%.5f,%.5f)\n",
                                 s, prevCv, cv, useTable ? "table" : (liveOk ? "live" : "config"),
                                 (double)s_baseY[s], (double)s_baseZ[s], (double)s_baseT[s],
                                 (double)s_deltaY[s], (double)s_deltaZ[s], (double)s_deltaT[s]);
                            // Unedited: leave the fields alone entirely.
                            if (actEdited && s_cfgObj[s]) ChaseComposeWriteVariant(s, s_cfgObj[s]);
                        }
                        else
                        {
                            SLog("chase: activation[%d] (cv %d->%d) baseline invalid - writes gated until captured\n",
                                 s, prevCv, cv);
                        }
                    }
                }
            }

            // In a chase view, read the car id directly from the active camera's
            // std::string at +0x290. This is the game's own camera->vehicle
            // binding and tracks swaps exactly. Feed it to the scanner.
            if (cv || s_cfgObj[0] || s_cfgObj[1])
            {
                // Chase camera car id is authoritative whenever a chase camera
                // is on screen; the driver seat-anchor path is gated off while
                // this flag is set (cleared on the DRIVER mode transition).
                if (cv) ScannerCameraCarActive(true);
                // Install the inline compose hook (code detour, permanent) so
                // our field write runs in the game's own compose thread before
                // it reads the camera fields -> truly instant, no jump.
                // Install for both chase config objects' camera pointers so it
                // catches the active variant regardless of MODE_CHASE_LOW/HIGH value.
                for (int s = 0; s < 2; s++)
                {
                    // Inline compose hooks are DISABLED: patching the game's
                    // own code makes it exit silently within ~1 min, even with
                    // a pure no-op detour (verified 2026-12-02). Do not call
                    // ProxyInstallInlineHook here.
                }
                static DWORD s_lastCarCheck = 0;
                // s_lastCarFromCam is file-scope (shared with the activation
                // fast-commit).
                // Poll faster while a swap is being confirmed: the 150 ms
                // cadence otherwise stacks on top of the stability window and
                // the saved edits of the incoming car land visibly late.
                const DWORD carPollMs = s_carChangePending ? 50 : 150;
                if (now - s_lastCarCheck >= carPollMs)
                {
                    s_lastCarCheck = now;
                    char carId[64] = {0};
                    if (cv && ReadChaseCameraCar(carId, sizeof(carId)) && carId[0])
                    {
                        // The chase camera's own car-id string is the game's
                        // authoritative camera->vehicle binding. A swap can
                        // make it flip between the outgoing and incoming id
                        // for a while, so a new id is normally held for 0.7 s
                        // before committing. Two cases commit immediately:
                        //   - the very first identification (no outgoing car
                        //     to protect), and
                        //   - an id the driver seat anchor already resolved
                        //     with certainty (independent signal agrees, e.g.
                        //     the swap happened in a driver/garage view).
                        const char* scanCar = ScannerCarId();
                        const bool anchorAgrees = scanCar && scanCar[0] &&
                            ScannerCarCertain() && _stricmp(scanCar, carId) == 0;
                        bool commit = false;
                        if (strcmp(carId, s_lastCarFromCam) == 0)
                        {
                            // Same car: any pending id was a transient flip.
                            if (s_pendingCar[0]) s_pendingCar[0] = 0;
                            s_carChangePending = false;
                        }
                        else if (anchorAgrees)
                        {
                            commit = true;
                        }
                        else if (strcmp(carId, s_pendingCar) != 0)
                        {
                            strcpy_s(s_pendingCar, sizeof(s_pendingCar), carId);
                            s_pendingSince = now;
                            // Suspend chase edits until the swap is confirmed:
                            // otherwise the writer keeps applying the outgoing
                            // car's base+delta on top of the new car's live
                            // rest before we can capture it. Only for a real
                            // car-to-car change: the initial identification has
                            // no outgoing car to protect against and the first
                            // edit is already live-anchored (s_rebaseLive).
                            s_carChangePending = (s_lastCarFromCam[0] != 0);
                            if (s_lastCarFromCam[0] == 0) commit = true;
                            else SLog("chase: car-change pending %s -> %s (writes held)\n",
                                      s_lastCarFromCam, carId);
                        }
                        else if (now - s_pendingSince < 700) { /* wait for stable id */ }
                        else commit = true;
                        if (commit) ChaseCommitCarChange(carId, cv);
                    }
                    else if (s_carChangePending && now - s_pendingSince > 5000)
                    {
                        // Camera string unreadable for 5 s while a swap was
                        // pending: stop suspending edits.
                        s_pendingCar[0] = 0;
                        s_carChangePending = false;
                    }
                }
            }

            // Field sampler: log the ACTIVE variant's live Y/T whenever they
            // change. Shows exactly what the game does with the values (keeps,
            // snaps back, or translates) without guessing from screenshots.
            if (cv && s_cfgObj[cv - 1])
            {
                static float  s_watchY[2] = { -1e30f, -1e30f }, s_watchT[2] = { -1e30f, -1e30f };
                static DWORD  s_watchAt = 0;
                if (now - s_watchAt >= 50)
                {
                    s_watchAt = now;
                    float wy = 0, wt = 0;
                    volatile float* fy = (volatile float*)(s_cfgObj[cv - 1] + kChaseFldY);
                    volatile float* ft = (volatile float*)(s_cfgObj[cv - 1] + kChaseFldT);
                    wy = *fy; wt = *ft;
                    if (fabsf(wy - s_watchY[cv - 1]) > 1e-5f || fabsf(wt - s_watchT[cv - 1]) > 1e-5f)
                    {
                        SLog("chase watch[%d]: Y=%.5f T=%.5f (want Y=%.5f T=%.5f base Y=%.5f T=%.5f)\n",
                             cv - 1, (double)wy, (double)wt,
                             (double)s_wantY[cv - 1], (double)s_wantT[cv - 1],
                             (double)s_stockY[cv - 1], (double)s_stockT[cv - 1]);
                        s_watchY[cv - 1] = wy;
                        s_watchT[cv - 1] = wt;
                    }
                }
            }

            // Baseline capture (event-driven, no timer): writes are gated
            // off until the baseline is valid, so the live fields are still
            // the game's clean values. Config block first (deterministic);
            // live-field capture only if the config block is unreadable.
            // Only the ACTIVE variant's fields belong to that variant.
            if (cv && s_chaseReady[cv - 1] && !s_baselineValid[cv - 1])
            {
                if (!ChaseBaselineFromConfig(cv - 1))
                    ChaseCaptureBaseline(cv - 1);
            }

            int wantedMode;
            if (cv)
            {
                static int s_prevActiveCv = 0;
                if (cv != s_prevActiveCv)
                {
                    s_prevActiveCv = cv;
                    // Cover the game's activation reset for the incoming view.
                    // (Hold reset itself lives at the cv edge after cv is
                    // computed - see s_lastCvSeen block above.)
                }
                s_lastChaseVariant = cv;
                wantedMode = cv;
            }
            else if (silence > 1200)
            {
                // Still no driver camera composing: we're in a chase view, just
                // in the middle of a variant switch. Keep the last known one.
                wantedMode = s_lastChaseVariant ? s_lastChaseVariant : MODE_CHASE_LOW;
            }
            else
            {
                s_lastChaseVariant = 0;
                wantedMode = MODE_DRIVER;   // driver composed this frame - switch now
            }
            if (wantedMode != g_mode)
            {
                g_mode = wantedMode;
                g_dragAxis = -1;
                // Do NOT recapture the baseline on a mode transition. The live
                // camera fields may already contain our applied slider offsets;
                // capturing then treats that modified value as the new stock,
                // which breaks ZERO and stacks offsets. Baselines are captured
                // only on a real car change (before offsets are applied).
                if (!ChaseMode())
                {
                    // Driver view: shader burst detection is active and can
                    // identify the car on its own.
                    ScannerCameraCarActive(false);
                }
                SLog("mode: %s (silence %lu ms)\n",
                     g_mode == MODE_CHASE_HIGH ? "CHASE HIGH" :
                     g_mode == MODE_CHASE_LOW  ? "CHASE LOW" : "DRIVER",
                     (unsigned long)silence);
                if (g_panel && g_overlayOn) InvalidateRect(g_panel, nullptr, FALSE);
            }
        }

        if (ChaseMode())
        {
            // Apply the live T tilt to the active follow-cam object. The write
            // persists, so it is skipped once applied until T/mode changes.
            ChaseApplyTilt();
            // chase mode edits the mediapc override, which is per-vehicle-independent;
            // leave the driver-family bookkeeping alone while it is down
        }
        else if (gen != g_seenCarGen || mgen != g_seenModeGen)
        {
            // Capture car+mode+generations as ONE consistent snapshot. Reading
            // car/mode again later in this branch raced with the compose thread
            // switching camera/car: the branch could pair the old cached
            // sliders with the new identity and persist them under the new
            // key (new car/mode then "inherited" the previous one's settings).
            char curCar[64] = {0};
            char curMode[32] = {0};
            uint32_t snapCarGen = gen, snapModeGen = mgen;
            if (!ScannerSnapshotCarMode(curCar, sizeof(curCar), curMode, sizeof(curMode),
                                        &snapCarGen, &snapModeGen))
            {
                curCar[0] = 0; curMode[0] = 0;
            }
            if (snapCarGen == g_seenCarGen && snapModeGen == g_seenModeGen)
            {
                // Nothing to process.
            }
            else
            {
                g_seenCarGen = snapCarGen;
                g_seenModeGen = snapModeGen;
                // the sliders still hold the outgoing camera's values - store them
                // under their own key before the restore replaces them
                if (s_lastCar[0] && s_lastMode[0])
                    RememberCamera(s_lastCar, s_lastMode);
                if (curCar[0] && strcmp(curCar, "?") != 0 && strcmp(curCar, "(unknown)") != 0 &&
                    curMode[0])
                {
                    bool wasKnown = (s_lastCar[0] != 0);
                    strncpy_s(s_lastCar, sizeof(s_lastCar), curCar, _TRUNCATE);
                    strncpy_s(s_lastMode, sizeof(s_lastMode), curMode, _TRUNCATE);
                    // No XML rebase at bind (see note at RebaseCarXmlForActiveCamera
                    // removal): the live compose hook applies the resumed offset
                    // on the game's stock base in the same compose.
                    RefreshBakedFromXml(curCar, curMode); // restores THIS snapshot's offsets + tilt
                    SaveAllCarOffsets();
                    if (g_panel && g_overlayOn) InvalidateRect(g_panel, nullptr, FALSE);
                    if (wasKnown)
                    {
                        // Only claim a resume when restored values are actually
                        // non-zero. A stock camera (all-zero entry or no entry)
                        // must never be reported - or displayed - as "resumed".
                        const bool anyEdit = fabsf(g_offX) >= 1e-4f || fabsf(g_offY) >= 1e-4f ||
                                             fabsf(g_offZ) >= 1e-4f || fabsf(g_offT) >= 1e-4f;
                        if (anyEdit)
                        {
                            SLog("overlay: %s [%s] t=%lu, sliders resumed\n",
                                 curCar, curMode, (unsigned long)GetTickCount());
                            ShowStatus("camera changed - sliders resumed");
                        }
                        else
                        {
                            SLog("overlay: %s [%s] t=%lu, no saved edits\n",
                                 curCar, curMode, (unsigned long)GetTickCount());
                        }
                    }
                }
            }
        }

        // Keep the scanner's per-(car, camera) store in sync with the sliders.
        // This is what makes the values the overlay SHOWS actually be the ones
        // the scanner applies - without it, edits made while entering a car
        // (resumed values, slider moves) were never handed to the camera.
        // PushOffsetsToCam re-checks the car/mode generation itself, so it
        // cannot migrate values into another camera's slot.
        if (!ChaseMode())
            PushOffsetsToCam();

        // repaint when the lock state changes (the sliders dim when locked)
        bool editableNow = ChaseMode() ? true : ScannerCamEditable();
        if (editableNow != g_wasEditable)
        {
            g_wasEditable = editableNow;
            if (g_panel && g_overlayOn) InvalidateRect(g_panel, nullptr, FALSE);
        }

        if (!IsWindow(g_gameHwnd)) g_gameHwnd = FindGameWindow();
        if (++tick % 30 == 0)  // ~0.5 s at ~16 ms/tick
            if (g_panel && g_overlayOn) InvalidateRect(g_panel, nullptr, FALSE);
        if (tick % 60 == 0)  // ~1 s
        {
            // keep the per-car memory in step with the sliders (they may
            // have been edited but not saved yet) - but never while a
            // car/camera change is unprocessed (same race as PushOffsetsToCam)
            if (ScannerCarGen() == g_seenCarGen && ScannerModeGen() == g_seenModeGen)
                RememberCar(ScannerCarId());
            SaveAllCarOffsets();
        }
        if (tick % 2 == 0)  // ~32 ms is plenty for window following
            PositionPanel();
        // Watchdog at 60 fps. The vtable hook handles instant chase writes;
        // this loop just keeps UI, offsets, and per-car detection alive.
        Sleep(16);
    }
    return 0;
}

static const wchar_t* kClass = L"FH6CamToolPanel";

static LRESULT CALLBACK PanelProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
{
    switch (msg)
    {
    case WM_PAINT:
        {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT wr{};
            GetClientRect(hwnd, &wr);
            int W = wr.right - wr.left, Hpx = wr.bottom - wr.top;
            // double-buffer to avoid flicker
            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, W, Hpx);
            HBITMAP oldBmp = (HBITMAP)SelectObject(mem, bmp);
            DrawPanel(mem, W, Hpx);
            BitBlt(hdc, 0, 0, W, Hpx, mem, 0, 0, SRCCOPY);
            SelectObject(mem, oldBmp);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }

    case WM_LBUTTONDOWN:
        {
            int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
            HoverZone hz = HitTest(x, y);
            // The two-click RESET arming belongs to RESET only: any other
            // click cancels it, so no other button can ever complete an
            // armed reset (and RESET always needs its own two clicks).
            if (hz != HZ_RESET) g_resetArmedUntil = 0;
            bool editable = ChaseMode() ? true : ScannerCamEditable();
            if (!editable && ((hz >= HZ_SLIDER0 && hz <= HZ_SLIDER3) ||
                              (hz >= HZ_KNOB0 && hz <= HZ_KNOB3)))
            {
                // the camera is not ours to edit - the sliders are locked
                ShowStatus("camera not editable");
                return 0;
            }
            if (!editable && hz == HZ_APPLY)
            {
                // APPLY stays blocked out of the car - report it like any apply failure
                ShowFlash("NOT APPLIED", "camera not editable (out of car)", false);
                return 0;
            }
            if (hz >= HZ_SLIDER0 && hz <= HZ_SLIDER3)
            {
                int axis = (int)hz - (int)HZ_SLIDER0;
                // All sliders are enabled in chase; Y moves the camera straight up/down.
                // Drag-only: merely TOUCHING a slider must not change its value.
                // The old click-to-set jumped the camera to the clicked position
                // (stored values from saved files could be far from it).
                g_dragAxis = axis;
                ChaseLogSliderTouch(axis);
                g_dragStartX = x;
                g_dragStartVal = AxisValue(axis);
                SetCapture(hwnd);
                return 0;
            }
            if (hz >= HZ_KNOB0 && hz <= HZ_KNOB3)
            {
                g_dragAxis = (int)hz - (int)HZ_KNOB0;
                ChaseLogSliderTouch(g_dragAxis);
                g_dragStartX = x;
                g_dragStartVal = AxisValue(g_dragAxis);
                SetCapture(hwnd);
                return 0;
            }
            if (hz == HZ_ZERO)
            {
                if (ChaseMode())
                {
                    int s = ChaseSel();
                    g_chaseVals[s] = kChaseStock[s];
                    g_chaseTilt[s] = 0.0f;      // T returns to level
                    // Explicitly write the stock baseline back now. Relying
                    // on the delta hold would restore its adopted (spring-
                    // drifted) base, not stock.
                    ChaseRestoreBaseline(s);
                    ShowStatus("chase sliders zeroed");
                    // InvalidateRect only marks the window dirty; WM_PAINT may
                    // not run for a while under the game's load. Force an
                    // immediate repaint so the sliders snap back at the click.
                    InvalidateRect(hwnd, nullptr, FALSE);
                    UpdateWindow(hwnd);
                    return 0;
                }
                g_offX = g_offY = g_offZ = g_offT = 0.0f;

                PushOffsetsToCam();
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
                return 0;
            }
            if (hz == HZ_APPLY)
            {
                // Chase values are per-car and saved in EVERY view. Also apply
                // the driver-cam offsets to XML when in a driver view.
                bool chaseSaved = SaveChaseValues();
                if (ChaseMode())
                {
                    if (chaseSaved) ShowFlash("applied", "", true);
                    else            ShowError("cant save");
                    InvalidateRect(hwnd, nullptr, FALSE);
                    UpdateWindow(hwnd);
                    return 0;
                }
                char why[96] = {0};
                bool applied = ApplyToCarXml(why, sizeof(why));
                if (!chaseSaved)
                    ShowError("cant save");
                else
                    ShowFlash(applied ? "applied" : "applied",
                              "", true);
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
                return 0;
            }
            if (hz == HZ_LOAD)
            {
                // Chase values are per-car and loaded in EVERY view. Also load
                // the driver-cam offsets from XML when in a driver view.
                bool chaseLoaded = LoadChaseValues();
                SLog("chase load: %s low=(%.3f,%.3f,%.3f,%.3f) high=(%.3f,%.3f,%.3f,%.3f)\n",
                     chaseLoaded ? "ok" : "FAILED",
                     (double)g_chaseVals[0].rad, (double)g_chaseVals[0].hgt, (double)g_chaseVals[0].tgt, (double)g_chaseTilt[0],
                     (double)g_chaseVals[1].rad, (double)g_chaseVals[1].hgt, (double)g_chaseVals[1].tgt, (double)g_chaseTilt[1]);
                if (ChaseMode())
                {
                    if (chaseLoaded)
                    {
                        ApplyLoadedChaseNow();
                        ShowFlash("loaded", "", true);
                    }
                    else
                        ShowError("cant load");
                    InvalidateRect(hwnd, nullptr, FALSE);
                    UpdateWindow(hwnd);
                    return 0;
                }
                // LoadSavedOffsets shows its own status ("saved offsets
                // loaded", "nothing saved to load", ...) and reports whether
                // anything was actually restored. Only flash "loaded" when
                // the driver offsets really loaded; a CHASE file existing is
                // unrelated to what the driver sliders show.
                const bool drvLoaded = LoadSavedOffsets();
                if (drvLoaded) ShowFlash("loaded", "", true);
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
                return 0;
            }
            if (hz == HZ_RESET)
            {
                DWORD now = GetTickCount();
                if (now < g_resetArmedUntil)
                {
                    g_resetArmedUntil = 0;
                    // Delete ALL of this car's saved view data (chase file,
                    // every camera's offsets and bakes) in EVERY view.
                    const char* car = ScannerCarId();
                    if ((!car || !car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0) &&
                        s_chaseCarId[0] && strcmp(s_chaseCarId, "?") != 0 &&
                        strcmp(s_chaseCarId, "(unknown)") != 0)
                        car = s_chaseCarId;   // chase-reported id as fallback
                    std::string path = ChaseValuesPath();
                    bool hadFile = !path.empty() && (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES);
                    DeleteAllCarViewData(car);
                    g_chaseVals[0] = kChaseStock[0];
                    g_chaseVals[1] = kChaseStock[1];
                    g_chaseTilt[0] = g_chaseTilt[1] = 0.0f;
                    // Actually restore the live camera fields. ChaseApplyTilt
                    // early-returns once all deltas are zero, so without this
                    // the camera keeps its modified values and RESET is a no-op.
                    if (ChaseMode()) ChaseRestoreBaseline(ChaseSel());
                    bool gone = path.empty() || (GetFileAttributesA(path.c_str()) == INVALID_FILE_ATTRIBUTES);
                    if (hadFile && !gone) ShowError("cant reset");
                    else if (ChaseMode()) ShowFlash("reset", "", true);
                    if (!ChaseMode()) ResetToStock();
                }
                else
                {
                    g_resetArmedUntil = now + 3000;
                    SLog("reset: armed - waiting for confirmation\n");
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (hz == HZ_HIDE) { g_overlayOn = false; PositionPanel(); return 0; }
            return 0;
        }

    case WM_MOUSEMOVE:
        if (g_dragAxis >= 0)
        {
            if (!ChaseMode() && !ScannerCamEditable())
            {
                // the camera stopped being ours mid-drag - drop the drag
                g_dragAxis = -1;
                ReleaseCapture();
                return 0;
            }
            int x = GET_X_LPARAM(l);

            // Relative drag: the value moves with the mouse from where the
            // drag started. No absolute jump to the cursor.
            float lim = AxisMax(g_dragAxis);
            const int trackW = S(kTrackW);
            float val = g_dragStartVal;
            if (trackW > 0)
                val += (float)(x - g_dragStartX) * (2.0f * lim / (float)trackW);
            if (val < -lim) val = -lim;
            if (val > lim) val = lim;
            SetAxisValue(g_dragAxis, val);
            PushOffsetsToCam();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        return 0;

    case WM_LBUTTONUP:
        if (g_dragAxis >= 0)
        {
            g_dragAxis = -1;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        return 0;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_TIMER:
        return 0;

    case WM_COMMAND:
        return 0;

    case WM_DESTROY:
        g_watchdogStop = true;
        g_writerStop = true;
        SLog("overlay: WM_DESTROY - saving settings for the current car\n");
        RememberCar(ScannerCarId());
        SaveAllCarOffsets();
        ScannerShutdown();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, w, l);
}

// Entry point for the panel thread. The dxgi.dll proxy creates this thread
// the first time the game composes the cockpit camera - by then the game is
// fully up, so all the UI/DPI setup can run safely from here.
DWORD WINAPI OverlayThreadMain(LPVOID)
{
    ProxyDiag("overlay: thread entered");
    // Prefer the game folder (fresh install, players expect the log next to
    // the game); fall back to %LOCALAPPDATA%\FH6CamTool on read-only folders.
    std::string logDir = ScannerDataDir(true);
    g_log = logDir.empty() ? nullptr : fopen((logDir + "\\fh6camtool.log").c_str(), "w");
    ProxyDiag(g_log ? "overlay: log opened" : "overlay: log NOT opened");
    ScannerInit(g_log);
    ProxyDiag("overlay: scanner init done");
    // the offsets file must be read before any car is detected - otherwise
    // every relaunch starts with an empty settings map and nothing resumes
    ScannerSettingsLoad();
    // Snapshot the game's ACTUAL chase stock from CameraSettings.ini into
    // kChaseStock. The hardcoded constants drift from the real values, which
    // made sliders show a false non-zero offset at startup (e.g. Z=+0.122).
    {
        ChaseVals iniStock[2];
        if (ReadChaseStockFromIni(iniStock))
        {
            memcpy(kChaseStock, iniStock, sizeof(kChaseStock));
            g_chaseStockFromIni = true;
        }
    }
    if (!LoadChaseValues())
    {
        // No saved file: start from the game's stock values.
        LoadChaseFromIni();
    }
    SLog("=== FH6 Cam Tool start (in-process) ===\n");
    SLog("chase stock: low t=%.6f high t=%.6f\n",
         (double)kChaseStock[0].tgt, (double)kChaseStock[1].tgt);
    // Scanner + settings are up: the camera hook may now touch tool state.
    g_toolReady.store(true, std::memory_order_release);
    // Loose XML overrides are PERSISTENT now: the baked Locators.xml stays in
    // place across launches so the game itself loads the user's edited
    // locator positions (no post-load write, no visible jump). The scanner
    // captures what the game actually loaded at bind (s_loadedBake) and every
    // absolute write is made relative to it, so a bake is never applied
    // twice. RESET still restores the current camera's locators to stock.
    // (Previously this called RestoreManagedGameFilesToStock().)

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);

    HINSTANCE hInst = GetModuleHandleW(nullptr);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = PanelProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kClass;
    wc.hbrBackground = CreateSolidBrush(RGB(24, 24, 28));
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    // DPI: match the primary monitor's scaling so text/handles stay readable
    HDC screenDC = GetDC(nullptr);
    g_dpi = GetDeviceCaps(screenDC, LOGPIXELSY);
    if (g_dpi <= 0) g_dpi = 96;
    ReleaseDC(nullptr, screenDC);
    const int kPanelW = S(320), kPanelH = S(292);

    // Fonts used by the paint path (created before first WM_PAINT)
    g_fontTitle = CreateFontW(S(22), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Consolas");
    g_fontMono  = CreateFontW(S(15), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Consolas");
    g_fontHint  = CreateFontW(S(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Consolas");
    g_fontSmall = CreateFontW(S(13), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, VARIABLE_PITCH, L"Consolas");
    SLog("dpi=%d panel=%dx%d\n", g_dpi, kPanelW, kPanelH);

    ProxyDiag("overlay: creating panel");
    // No WS_EX_TOPMOST style: PositionPanel toggles the panel's z-band with
    // the game's foreground state (topmost only while the game is fg), so
    // it lives on the game's layer instead of floating over everything.
    g_panel = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClass, L"FH6 Cam Tool",
        WS_POPUP | WS_CLIPCHILDREN,
        100, 100, kPanelW, kPanelH, nullptr, nullptr, hInst, nullptr);
    if (!g_panel)
    {
        SLog("panel create failed err=%lu\n", GetLastError());
        return 0;
    }
    SetLayeredWindowAttributes(g_panel, 0, 242, LWA_ALPHA);

    // (no child controls: everything is custom-painted)

    SLog("panel created hwnd=%p gameHwnd=%p\n", (void*)g_panel, (void*)g_gameHwnd);
    PositionPanel();
    SLog("initial positioning done\n");
    // Discover the two chase config objects (their vtable pointers aren't
    // stable addresses, so this scans once in the background; self-heals if
    // the game creates them lazily).
    {
        HANDLE th = CreateThread(nullptr, 0, ChaseObjDiscoverThread, nullptr, 0, nullptr);
        if (th) CloseHandle(th);
    }
    HANDLE watchdog = CreateThread(nullptr, 0, WatchdogThread, nullptr, 0, nullptr);
    if (watchdog) CloseHandle(watchdog);
    // Chase writer thread: sole driver of ChaseComposeWriteVariant (the
    // compose hooks call the same function if they ever fire).
    {
        HANDLE th = CreateThread(nullptr, 0, ChaseWriterThread, nullptr, 0, nullptr);
        if (th) CloseHandle(th);
    }
    // Per-car camera base table scanner: finds the game's in-memory table
    // and patches the Low/High entries so its own activation starts at the
    // edited values (no jump). Runs only when an edit needs a table.
    {
        HANDLE th = CreateThread(nullptr, 0, ChaseBaseTableScanThread, nullptr, 0, nullptr);
        if (th) CloseHandle(th);
    }
    MSG m{};
    while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}

