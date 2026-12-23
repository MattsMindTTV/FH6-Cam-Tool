// scanner.cpp - in-process FH6 Cam Tool scanner & offset writer.
//
// The dxgi.dll proxy hooks the camera's vtable slot 0x60, and that hook runs
// on every frame the game composes the camera. It hands us `self` - the
// live camera object pointer directly - so no out-of-process probing
// or heap scanning is needed. In-process reads/writes replace RPM/WPM.
#include <windows.h>
#include <immintrin.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <atomic>
#include <string>
#include <map>
#include <mutex>
#include <array>
#include <vector>
#include <algorithm>
#include <set>
#include <set>
#include <cwchar>
#include "scanner.h"
#include "zipex.h"

// --- camera offsets ---
static constexpr uint32_t kOffSeat      = 0x530;  // driver seat anchor (X = seatCamX)
static constexpr uint32_t kOffCarBase   = 0x540;  // camera offset (carBase)
static constexpr uint32_t kOffDriverTag = 0x610;  // the camera class name ("Driver\0" etc.)

static void EnsureSetLock();   // defined later in this file
static void MemScanStep();     // defined later in this file
static void MemUpdateCar();    // defined later in this file
static const char* LooseOverrideExact(uint32_t bits, float anchorY, float anchorZ);
// Current-car memory scanner state (defined below, before ScanWorker):
static std::set<uintptr_t>   s_memPtrCands;   // candidate pointer addresses
static std::string           s_memCar;        // memory-detected current car
static uintptr_t             s_memScanAddr = 0;
static bool                  s_memScanActive = true;
static size_t                s_memScanTotal = 0;
static std::map<uintptr_t, std::string> s_memPtrLastTarget; // each pointer's last known target
static bool                  s_memScanComplete = false;     // set when full memory scan finished
static bool                  s_memInitialCarSet = false;    // initial car established

std::atomic<bool> g_toolReady{ false };
extern bool g_overlayOn;

static FILE* s_log = nullptr;
bool ScannerLogReady() { return s_log != nullptr; }
void SLog(const char* fmt, ...)
{
    if (!s_log) return;
    // Elapsed-time prefix so a remote log can be correlated with game events
    // (loads, camera switches) without adding extra lines.
    static DWORD t0 = 0;
    DWORD now = GetTickCount();
    if (!t0) t0 = now;
    DWORD el = now - t0;
    fprintf(s_log, "[%lu.%03lu] ", el / 1000, el % 1000);
    va_list a; va_start(a, fmt);
    vfprintf(s_log, fmt, a);
    va_end(a);
    fflush(s_log);
}

// --- anchor table ---
const SeatAnchor kSeatAnchors[] = {
#include "seat_anchors.inc"
};
const size_t kSeatAnchorCount = sizeof(kSeatAnchors) / sizeof(kSeatAnchors[0]);

static uint32_t FloatBits(float f)
{
    uint32_t u; memcpy(&u, &f, 4); return u;
}

struct SeatCand { const char* name; float y, z; };
static std::map<uint32_t, std::vector<SeatCand>> s_seatXCands;
static std::map<std::string, const char*> s_anchorLower;
static std::map<std::string, std::array<float, 3>> s_carNameToLF;
static std::map<std::string, std::array<float, 3>> s_carNameToRF;

// A handful of cars anchor the cockpit camera slightly off their seatCam
// locator (the game positions the eye, not the seat). Keyed by the exact
// float bits the game writes. NIS_FairladyZ_03 is RHD: its anchor sits on the
// +X (driver) side, 2.4 mm outboard of carLocator_seatCamRF (0.350128), so
// the seatCamLF table can never match it.
static std::map<uint32_t, std::string> s_extraAnchor;
static void BuildExtraAnchors()
{
    if (!s_extraAnchor.empty()) return;
    s_extraAnchor[0x3eb4816fu] = "NIS_FairladyZ_03";   // live anchor 0.352550
}

struct AnchorTriple
{
    uint32_t x, y, z;
    bool operator<(const AnchorTriple& o) const
    {
        if (x != o.x) return x < o.x;
        if (y != o.y) return y < o.y;
        return z < o.z;
    }
};
static std::map<AnchorTriple, std::string> s_extraAnchorFull;

// Learned anchor->car mappings, captured from camera reads that
// followed a successful file-hook identity promotion. Persists across
// sessions so obscure cars we don't stock are identified forever.
static std::map<AnchorTriple, std::string> s_learnedAnchors;

// The identity the file hook resolved for this session's incoming car.
// Used as a fallback when the camera anchor can't be resolved (suspension-
// modified cars or cars not present in the stock catalog).
static char s_fileHookIdentity[64] = {0};

// The car the game is switching TO, taken from the file hook. The scanner
// worker owns s_fileHookIdentity, but the hook thread needs to know the
// incoming car too - so it is published here under a lock.
static char s_incomingCar[64] = {0};
static CRITICAL_SECTION s_incLock;
static bool s_incLockReady = false;

static void SetIncomingCar(const char* name)
{
    if (!s_incLockReady) { InitializeCriticalSection(&s_incLock); s_incLockReady = true; }
    EnterCriticalSection(&s_incLock);
    if (name && name[0]) strncpy_s(s_incomingCar, sizeof(s_incomingCar), name, _TRUNCATE);
    else s_incomingCar[0] = 0;
    LeaveCriticalSection(&s_incLock);
}
static bool GetIncomingCar(char* out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = 0;
    if (!s_incLockReady) return false;
    EnterCriticalSection(&s_incLock);
    strncpy_s(out, cap, s_incomingCar, _TRUNCATE);
    out[cap - 1] = 0;
    LeaveCriticalSection(&s_incLock);
    return out[0] != 0;
}

// The car the game opened right before the camera rebinds. Recorded at each
// fresh camera lock (not on every frame) - this IS the car the game composed.
static char s_bindCar[96] = {0};

// Guards s_learnedAnchors: the hook thread reads it from ProbeCameraObject,
// the ScanWorker thread reads and appends from RefreshCarIdentity / LearnAnchor.
//
// A native Win32 critical section, NOT std::mutex: std::mutex pulls in
// libwinpthread, a SEPARATE runtime DLL. With that dependency the DLL only
// loads on machines that already have that runtime installed - everywhere else
// the game silently fails to load dxgi.dll and the tool never starts at all.
// Keeping every non-system dependency out of the import table is what makes
// this DLL portable to other PCs.
static CRITICAL_SECTION s_learnedLock;
static INIT_ONCE s_learnedLockInit = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK InitLearnedLock(PINIT_ONCE, PVOID, PVOID*)
{
    InitializeCriticalSection(&s_learnedLock);
    return TRUE;
}
struct LearnedLock
{
    LearnedLock()
    {
        InitOnceExecuteOnce(&s_learnedLockInit, InitLearnedLock, nullptr, nullptr);
        EnterCriticalSection(&s_learnedLock);
    }
    ~LearnedLock() { LeaveCriticalSection(&s_learnedLock); }
};
static void BuildExtraAnchorFull()
{
    if (!s_extraAnchorFull.empty()) return;
    // NIS_SilviaKs_94 and NIS_SilviaKs_98 share their seatCam data exactly -
    // only their interiors differ, so the game puts the eye in a different place.
    s_extraAnchorFull[AnchorTriple{ 0x3eb5b292u, 0x3f1a0e94u, 0xbef14f84u }] = "NIS_SilviaKs_94";
    s_extraAnchorFull[AnchorTriple{ 0x3eb5b292u, 0x3f1bb2ffu, 0xbf03229eu }] = "NIS_SilviaKs_98";
    // NIS_FairladyZ_03 anchors 2.4 mm outboard of its seatCamRF
    s_extraAnchorFull[AnchorTriple{ 0x3eb4816fu, 0x3f1791ccu, 0xbf1f4640u }] = "NIS_FairladyZ_03";
}

static void ParseLearnedLine(const char* line, const char* fallbackName)
{
    unsigned long x = 0, y = 0, z = 0;
    char name[64] = {0};
    int n = sscanf_s(line, "%08lx %08lx %08lx %63s", &x, &y, &z, name, _countof(name));
    if (n == 4)
    {
        LearnedLock lk;
        s_learnedAnchors[AnchorTriple{ (uint32_t)x, (uint32_t)y, (uint32_t)z }] = name;
    }
    else if (n == 3 && fallbackName && fallbackName[0])
    {
        LearnedLock lk;
        s_learnedAnchors[AnchorTriple{ (uint32_t)x, (uint32_t)y, (uint32_t)z }] = fallbackName;
    }
}

static void LoadLearnedAnchors()
{
    std::string dir = ScannerDataDir(true);
    if (dir.empty()) return;

    // 1) Legacy game-root file: load it and migrate every line into that car's
    //    own mediapc\Cars\<Car>\fh6camtool_anchor.txt file.
    const std::string legacy = dir + "\\fh6camtool_learned.txt";
    bool hadLegacy = false;
    FILE* f = fopen(legacy.c_str(), "rb");
    if (f)
    {
        hadLegacy = true;
        char line[256];
        while (fgets(line, sizeof(line), f))
        {
            ParseLearnedLine(line, nullptr);
            unsigned long x = 0, y = 0, z = 0;
            char name[64] = {0};
            if (sscanf_s(line, "%08lx %08lx %08lx %63s", &x, &y, &z, name, _countof(name)) == 4)
            {
                const std::string target = ScannerCarDataPath(name, "fh6camtool_anchor.txt");
                if (!target.empty())
                {
                    FILE* tf = fopen(target.c_str(), "ab");
                    if (tf)
                    {
                        fprintf(tf, "%08lx %08lx %08lx %s\n", x, y, z, name);
                        fclose(tf);
                    }
                }
            }
        }
        fclose(f);
    }

    // 2) Per-car anchor files in mediapc\Cars\<Car>\fh6camtool_anchor.txt.
    const std::string carsDir = dir + "\\mediapc\\Cars";
    WIN32_FIND_DATAA fd{};
    HANDLE h = FindFirstFileA((carsDir + "\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
            const std::string p = carsDir + "\\" + fd.cFileName + "\\fh6camtool_anchor.txt";
            FILE* pf = fopen(p.c_str(), "rb");
            if (!pf) continue;
            char line[256];
            while (fgets(line, sizeof(line), pf)) ParseLearnedLine(line, fd.cFileName);
            fclose(pf);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (hadLegacy) DeleteFileA(legacy.c_str());

    size_t learnedCount;
    {
        LearnedLock lk;
        learnedCount = s_learnedAnchors.size();
    }
    if (learnedCount)
        SLog("scanner: loaded %zu learned anchor match(es) from per-car files\n", learnedCount);
}

static void LearnAnchor(uint32_t bits, float ay, float az, const char* name)
{
    if (!name || !name[0]) return;
    AnchorTriple key;
    key.x = bits; key.y = FloatBits(ay); key.z = FloatBits(az);
    {
        LearnedLock lk;
        if (s_learnedAnchors.find(key) != s_learnedAnchors.end()) return;
        s_learnedAnchors[key] = name;
    }
    const std::string path = ScannerCarDataPath(name, "fh6camtool_anchor.txt");
    if (path.empty()) return;
    FILE* f = fopen(path.c_str(), "ab");
    if (!f)
    {
        SLog("scanner: could not append learned anchor to %s (err=%lu)\n", path.c_str(), GetLastError());
        return;
    }
    fprintf(f, "%08lx %08lx %08lx %s\n", (unsigned long)key.x, (unsigned long)key.y, (unsigned long)key.z, name);
    fclose(f);
}

static void BuildSeatXMap()
{
    if (!s_seatXCands.empty()) return;
    for (size_t a = 0; a < sizeof(kSeatAnchors) / sizeof(kSeatAnchors[0]); a++)
    {
        const SeatAnchor& s = kSeatAnchors[a];
        s_seatXCands[FloatBits(s.lfX)].push_back(SeatCand{ s.name, s.lfY, s.lfZ });
        s_seatXCands[FloatBits(s.rfX)].push_back(SeatCand{ s.name, s.rfY, s.rfZ });
        s_carNameToLF[s.name] = { s.lfX, s.lfY, s.lfZ };
        s_carNameToRF[s.name] = { s.rfX, s.rfY, s.rfZ };
        std::string lower;
        lower.reserve(strlen(s.name));
        for (const char* p = s.name; *p; ++p) lower += (char)tolower((unsigned char)*p);
        s_anchorLower[lower] = s.name;
    }
    SLog("scanner: seat map built, %zu distinct seatCam X values (LF+RF)\n", s_seatXCands.size());
}

// Canonical anchor-table spelling of a car id, using the lowercase lookup
// built once in BuildSeatXMap (avoids allocating/lowercasing every anchor on
// each call). Falls back to the input when the car is not in the catalog.
static const char* CanonicalAnchorName(const char* name)
{
    if (!name || !name[0]) return name;
    if (!s_anchorLower.empty())
    {
        char lower[64];
        size_t n = 0;
        for (; name[n] && n + 1 < sizeof(lower); n++)
            lower[n] = (char)tolower((unsigned char)name[n]);
        lower[n] = 0;
        auto it = s_anchorLower.find(lower);
        if (it != s_anchorLower.end()) return it->second;
        return name;
    }
    for (size_t a = 0; a < kSeatAnchorCount; a++)
        if (_stricmp(kSeatAnchors[a].name, name) == 0) return kSeatAnchors[a].name;
    return name;
}

// Resolve an anchor to a car.
//   - explicit observed-anchor overrides win (hand-verified),
//   - otherwise the anchor X must be bit-exact against a seat-cam locator,
//   - and when several cars share that X the anchor's Y/Z breaks the tie.
static const char* ResolveCar(uint32_t bits, float anchorY, float anchorZ, bool* certain)
{
    if (certain) *certain = false;

    AnchorTriple key;
    key.x = bits;
    key.y = FloatBits(anchorY);
    key.z = FloatBits(anchorZ);
    {
        LearnedLock lk;
        auto learned = s_learnedAnchors.find(key);
        if (learned != s_learnedAnchors.end()) { if (certain) *certain = true; return learned->second.c_str(); }
    }
    auto full = s_extraAnchorFull.find(key);
    if (full != s_extraAnchorFull.end())
    {
        if (certain) *certain = true;
        return full->second.c_str();
    }

    auto ex = s_extraAnchor.find(bits);
    if (ex != s_extraAnchor.end())
    {
        if (certain) *certain = true;
        return ex->second.c_str();
    }

    // A car whose baked XML override the game has loaded carries that XML's
    // own seat values - exact X bits plus shifted Y/Z. A unique exact match
    // there outranks the stock table, whose Y/Z scoring the bake throws off.
    if (const char* loose = LooseOverrideExact(bits, anchorY, anchorZ))
    {
        if (certain) *certain = true;
        return loose;
    }

    auto it = s_seatXCands.find(bits);
    if (it == s_seatXCands.end() || it->second.empty())
        return nullptr;
    const std::vector<SeatCand>& cands = it->second;

    bool oneCar = true;
    for (size_t i = 1; i < cands.size(); i++)
        if (strcmp(cands[i].name, cands[0].name) != 0) { oneCar = false; break; }
    if (oneCar)
    {
        if (certain) *certain = true;
        return cands[0].name;
    }

    const float kEyeToSeatY = 0.30f;
    const float kEyeToSeatZ = 0.11f;
    float best = 1e30f, second = 1e30f;
    const char* bestName = nullptr;
    for (size_t i = 0; i < cands.size(); i++)
    {
        float score = fabsf(cands[i].y - (anchorY + kEyeToSeatY)) +
                      0.25f * fabsf(cands[i].z - (anchorZ + kEyeToSeatZ));
        if (score < best) { second = best; best = score; bestName = cands[i].name; }
        else if (score < second) second = score;
    }
    // A clear winner in the Y/Z score is as good as a unique X: accept it.
    // A close call stays a tie-break (refused) - wrong names are worse.
    if (certain && bestName && (second - best) > 0.15f) *certain = true;
    return bestName;
}

// --- paths the ANSI CRT can actually open ---------------------------------
// The game may live under a path with characters outside the active ANSI code
// page (e.g. a non-English Windows user name, or a Steam library called
// "Spiele/Juegos"). GetModuleFileNameA + fopen silently fail there. The NTFS
// 8.3 short name is plain ASCII and points at the same directory, so use it
// when available; otherwise fall back to the old ANSI conversion.
static bool ModuleDirShortA(HMODULE mod, char* out, size_t cap)
{
    if (!out || cap == 0) return false;
    wchar_t w[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(mod, w, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    wchar_t* slash = wcsrchr(w, L'\\');
    if (!slash) return false;
    *slash = 0;

    // NTFS 8.3 short name: plain ASCII, so fopen/CreateDirectoryA work even
    // when the real path has characters outside the ANSI code page.
    wchar_t shortPath[MAX_PATH] = {0};
    DWORD m = GetShortPathNameW(w, shortPath, MAX_PATH);
    const wchar_t* use = (m && m < MAX_PATH) ? shortPath : w;
    int a = WideCharToMultiByte(CP_ACP, 0, use, -1, out, (int)cap, nullptr, nullptr);
    return a > 0;
}

std::string ScannerGameDir()
{
    char path[MAX_PATH] = {0};
    if (!ModuleDirShortA(nullptr, path, sizeof(path))) return std::string();
    return std::string(path);
}

// --- mediapc\Cars tree bootstrap ------------------------------------------
// The loose-override feature reads (and the panel writes) files under
// <game>\mediapc\Cars\. Nothing ships that folder, so on a fresh install it
// does not exist. The tool creates the tree for the user - parent first,
// then child - and never deletes or overwrites anything. If creation fails
// (read-only folder, mediapc already present as a file, ...) XML override
// support degrades gracefully: scanning finds nothing and writes are
// refused, exactly as if no override existed.
bool ScannerEnsureMediappcCarsDir()
{
    // Anchor on THIS module (the dxgi.dll proxy), not on the exe, so the
    // tree is always created in the same place the DLL lives.
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&ScannerEnsureMediappcCarsDir, &self))
    {
        SLog("scanner: GetModuleHandleExW failed (err=%lu) - cannot ensure mediapc\\Cars\n",
             GetLastError());
        return false;
    }

    char modulePath[MAX_PATH];
    if (!ModuleDirShortA(self, modulePath, sizeof(modulePath)))
    {
        SLog("scanner: cannot resolve the module folder - cannot ensure mediapc\\Cars\n");
        return false;
    }

    char mediapc[MAX_PATH];
    snprintf(mediapc, sizeof(mediapc), "%s\\mediapc", modulePath);
    char cars[MAX_PATH];
    snprintf(cars, sizeof(cars), "%s\\Cars", mediapc);

    DWORD a = GetFileAttributesA(mediapc);
    if (a == INVALID_FILE_ATTRIBUTES)
    {
        if (!CreateDirectoryA(mediapc, nullptr))
        {
            SLog("scanner: could not create %s (err=%lu) - XML override support disabled\n",
                 mediapc, GetLastError());
            return false;
        }
        SLog("scanner: created %s\n", mediapc);
    }
    else if (!(a & FILE_ATTRIBUTE_DIRECTORY))
    {
        SLog("scanner: %s exists and is not a directory - refusing to touch it; XML override support disabled\n",
             mediapc);
        return false;
    }

    a = GetFileAttributesA(cars);
    if (a == INVALID_FILE_ATTRIBUTES)
    {
        if (!CreateDirectoryA(cars, nullptr))
        {
            SLog("scanner: could not create %s (err=%lu) - XML override support disabled\n",
                 cars, GetLastError());
            return false;
        }
        SLog("scanner: created %s\n", cars);
    }
    else if (!(a & FILE_ATTRIBUTE_DIRECTORY))
    {
        SLog("scanner: %s exists and is not a directory - refusing to touch it; XML override support disabled\n",
             cars);
        return false;
    }

    return true;
}

// --- loose XML overrides (mediapc\Cars\<CAR>\Locators.xml) ---
const char* ScannerLooseOverride(uint32_t bits, float anchorX);

// A seat anchor seen in a loose override XML. `ambiguous` is set when two
// different cars claim the exact same X bits - such an entry can never name a
// car on its own.
struct LooseCand { std::string car; float y = 0, z = 0; bool ambiguous = false; };
static std::map<uint32_t, LooseCand> s_looseCache;
static bool s_looseScanned = false;
static DWORD s_looseScanTick = 0;
static constexpr DWORD kLooseRescanMs = 5000;

// Exact lookup in the loose-override data: the camera anchor carries the XML's
// own seat values (stock + bake), so a unique match on X bits AND Y/Z is the
// car whose baked override the game has loaded. Returns null if the X is
// ambiguous (two cars share it) or no override matches.
static void RescanLooseOverrides();
static const char* LooseOverrideExact(uint32_t bits, float anchorY, float anchorZ)
{
    DWORD now = GetTickCount();
    if (!s_looseScanned || (now - s_looseScanTick) > kLooseRescanMs)
        RescanLooseOverrides();
    auto it = s_looseCache.find(bits);
    if (it == s_looseCache.end()) return nullptr;
    if (it->second.ambiguous) return nullptr;
    if (fabsf(anchorY - it->second.y) > 0.02f || fabsf(anchorZ - it->second.z) > 0.02f)
        return nullptr;
    return it->second.car.c_str();
}

static void RescanLooseOverrides()
{
    s_looseScanned = true;
    s_looseScanTick = GetTickCount();
    s_looseCache.clear();

    // fresh installs may not have the tree - create it rather than silently
    // finding no overrides ever
    if (!ScannerEnsureMediappcCarsDir())
    {
        SLog("scanner: mediapc\\Cars unavailable - loose override scan skipped\n");
        return;
    }

    char modulePath[MAX_PATH];
    if (!ModuleDirShortA(nullptr, modulePath, sizeof(modulePath)))
    {
        SLog("scanner: cannot resolve the game folder for loose overrides\n");
        return;
    }

    char bench[MAX_PATH];
    snprintf(bench, sizeof(bench), "%s\\mediapc\\Cars\\", modulePath);
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s*", bench);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
    {
        SLog("scanner: FindFirstFileA failed (err=%lu) for pattern '%s'\n", GetLastError(), pattern);
        return;
    }

    int found = 0;
    do
    {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        std::string car = fd.cFileName;
        if (car == "." || car == ".." || car == "_library") continue;
        char xmlpath[MAX_PATH];
        snprintf(xmlpath, sizeof(xmlpath), "%s%s\\Locators.xml", bench, car.c_str());

        FILE* f = fopen(xmlpath, "rb");
        if (!f)
        {
            // maybe the path is wrong — try it
            continue;
        }
        std::string txt;
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) txt.append(buf, n);
        fclose(f);

        auto findVal = [&](const char* marker, float& out) -> bool {
            size_t p = txt.find(marker);
            if (p == std::string::npos) return false;
            p = txt.find("value._41=\"", p);
            if (p == std::string::npos) return false;
            p += strlen("value._41=\"");   // 11 chars
            size_t e = txt.find('"', p);
            if (e == std::string::npos) e = txt.size();
            out = (float)atof(txt.substr(p, e - p).c_str());
            return true;
        };
        auto findVal2 = [&](const char* marker, const char* attr, float& out) -> bool {
            size_t p = txt.find(marker);
            if (p == std::string::npos) return false;
            p = txt.find(attr, p);
            if (p == std::string::npos) return false;
            p += strlen(attr);             // same length as value._41="
            size_t e = txt.find('"', p);
            if (e == std::string::npos) e = txt.size();
            out = (float)atof(txt.substr(p, e - p).c_str());
            return true;
        };
        float lfx = 0, lfy = 0, lfz = 0, rfx = 0, rfy = 0, rfz = 0;
        if (findVal("carLocator_seatCamLF", lfx) &&
            findVal2("carLocator_seatCamLF", "value._42=\"", lfy) &&
            findVal2("carLocator_seatCamLF", "value._43=\"", lfz) &&
            findVal("carLocator_seatCamRF", rfx) &&
            findVal2("carLocator_seatCamRF", "value._42=\"", rfy) &&
            findVal2("carLocator_seatCamRF", "value._43=\"", rfz))
        {
            auto addLoose = [&](float x, float y, float z) {
                const uint32_t key = FloatBits(x);
                auto itc = s_looseCache.find(key);
                if (itc == s_looseCache.end())
                {
                    LooseCand c;
                    c.car = car; c.y = y; c.z = z;
                    s_looseCache[key] = c;
                }
                else if (itc->second.car != car)
                {
                    itc->second.ambiguous = true;
                }
            };
            addLoose(lfx, lfy, lfz);
            addLoose(rfx, rfy, rfz);
            found++;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    // rescan happens periodically; only log when the override count changes
    static int s_lastLooseRegistered = -1;
    if (found != s_lastLooseRegistered)
    {
        s_lastLooseRegistered = found;
        SLog("scanner: registered %d loose XML override(s)\n", found);
    }
}

const char* ScannerLooseOverride(uint32_t bits, float /*anchorX*/)
{
    DWORD now = GetTickCount();
    if (!s_looseScanned || (now - s_looseScanTick) > kLooseRescanMs)
        RescanLooseOverrides();
    auto it = s_looseCache.find(bits);
    if (it == s_looseCache.end() || it->second.ambiguous) return nullptr;
    return it->second.car.c_str();
}

// --- shared camera pointer (written by the hook every frame) ---
static std::atomic<void*> s_camObj{ nullptr };
static std::atomic<bool>  s_camLocked{ false };
static std::atomic<bool>  s_camInCar{ false };
static std::atomic<bool>  s_camEditable{ false };
static std::atomic<uint32_t> s_lastHookTick{ 0 };

static float s_seatBase[4] = {0,0,0,0};
static bool  s_seatBaseHave = false;

// ---------------------------------------------------------------------------
// Camera modes - which camera the player is actually looking through
// ---------------------------------------------------------------------------
// The game composes exactly ONE camera at a time: the one on screen. It
// names its own class in a string inside the camera object (offset 0x610) -
// "Driver" for the two interior views (the dashboard view and the cockpit
// view), "Hood", "BumperHigh", ... Measured on the live game, the composition
// counter of the previous class stops dead the moment the next one starts, so
// the class being composed right now IS the camera the player is looking
// through. (The two interior views both tag "Driver"; ReadCameraMode splits
// them into "Dash" and "Cockpit" via the +0x48 node pointer.)
//
// That class name is the key of every per-camera setting: the user edits the
// camera they can see, and each camera keeps its own numbers.
static constexpr int kMaxModes = 8;

struct ModeState
{
    char   name[32];
    void*  obj = nullptr;          // the camera object of this class (last seen)
    float  base[4] = {0,0,0,0};    // the game's own carBase for that object
    float  written[4] = {0,0,0,0}; // what we last wrote into it
    bool   seen = false;
};

static ModeState s_modes[kMaxModes];
static int        s_modeCount = 0;
// The baked XML values the game actually LOADED into this camera at its last
// bind. The subtraction must use these, not the current marker: pressing
// APPLY rewrites the marker, and following it made the camera jump by the
// still-loaded bake.
static float      s_loadedBake[3] = { 0, 0, 0 };
static bool       s_loadedBakeValid = false;
// Per-mode loaded bake (what the game actually loaded for that camera at its
// bind, as decided by the capture match). The inactive-object holder uses
// this - not the settings baked record - so its absolute target equals the
// hook's target whether the table was stock or APPLY-edited at car load.
static float      s_modeBakeLoaded[8][3] = {};
// Bind-capture cache for s_loadedBake: the bake in memory belongs to the
// camera object that bound last, not to whatever the XML says NOW (APPLY
// rewrites the file while the game keeps the old bake until the car reloads).
static void*      s_bakeCapObj = nullptr;
static char       s_bakeCapCar[64] = {0};
static char       s_bakeCapMode[32] = {0};
static float      s_vecDeltaSeat[3] = {0,0,0};   // holder's last written seat vec delta
// SRWLOCK_INIT is zero-initialised at load: no lazy InitializeCriticalSection
// race between the compose/render thread and the watchdog/worker threads.
static SRWLOCK    s_modeLock = SRWLOCK_INIT;
static std::atomic<uint32_t> s_modeGen{ 0 };
static char       s_activeMode[32] = {0};

// Read the camera class name out of a camera object.
//
// The game has two almost identical interior cameras - the dashboard view and
// the cockpit view - and hands our hook the same class tag "Driver" for both.
// They even share one vtable. What actually tells them apart: the dashboard
// camera's object carries a non-zero pair of fixed constants in its preset
// block (observed 0x368637BD / 0x3CF5C28F at +0xC0/+0xC8, bit-identical across
// boots and view switches); the cockpit camera leaves them zero. (The +0x48
// pointer looked like a candidate at first, but it turned out to track the
// CURRENTLY ACTIVE interior view - it swaps between the two objects as the
// player cycles views - so it cannot be used for identity.)
// The game never sees these two names - "Dash" and "Cockpit" are our names,
// picked to match what the views show.
void ScannerReadCameraMode(void* obj, char* out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!obj) return;
    const char* t = (const char*)obj + kOffDriverTag;
    size_t n = 0;
    while (n + 1 < cap && t[n] >= 32 && t[n] < 127) { out[n] = t[n]; n++; }
    out[n] = 0;

    // Distinguish the two interior views. They are indistinguishable by class
    // tag, vtable or seat anchor - both objects tag "Driver" and share the
    // same vtable. The dashboard instance carries non-zero preset constants
    // at +0xC0/+0xC8; the cockpit instance leaves them zero.
    if (strcmp(out, "Driver") == 0)
    {
        // Object is a live Driver camera (caller is composing it / the scanner
        // already locked it), so a direct read inside the object is safe. The
        // old VirtualQuery pair ran 1-2 times per compose for nothing.
        uint32_t c0 = 0, c8 = 0;
        memcpy(&c0, (const char*)obj + 0xC0, sizeof(c0));
        memcpy(&c8, (const char*)obj + 0xC8, sizeof(c8));
        strcpy_s(out, cap, (c0 != 0 || c8 != 0) ? "Dash" : "Cockpit");
    }
}

// Is this object really a camera? The hook now runs for EVERY camera class
// the game has (cockpit, hood, bumper, wheels, chase, ...) and a wrong
// object must never be written to. A camera names its class in a short
// printable identifier and carries two finite, plausible float vectors.
bool ScannerIsCameraObject(void* obj, const char* mode)
{
    if (!obj) return false;
    if (!mode || !mode[0]) return false;
    // HARD ALLOWLIST: only the driver-family cameras have the layout our
    // offset/tilt writes expect. Sibling vtables (wheels, chase, ...) pass the
    // generic tag+floats test but a write into them corrupts game memory and
    // crashes with 0xc0000005. Never write to anything outside this list.
    static const char* kDriverTags[] = {
        "Driver", "Dash", "Cockpit", "Hood", "BumperHigh", "Bumper", "BumperLow"
    };
    bool allowed = false;
    for (auto t : kDriverTags) if (strcmp(mode, t) == 0) { allowed = true; break; }
    if (!allowed) return false;
    size_t n = strlen(mode);
    if (n < 3 || n > 24) return false;
    for (size_t i = 0; i < n; i++)
    {
        const char c = mode[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_')) return false;
    }
    float seat[4] = {0,0,0,0};
    memcpy(seat, (char*)obj + kOffSeat, sizeof(seat));
    if (!std::isfinite(seat[0]) || !std::isfinite(seat[1]) || !std::isfinite(seat[2])) return false;
    if (fabsf(seat[0]) > 100.0f || fabsf(seat[1]) > 100.0f || fabsf(seat[2]) > 100.0f) return false;
    float cb[4] = {0,0,0,0};
    memcpy(cb, (char*)obj + kOffCarBase, sizeof(cb));
    if (!std::isfinite(cb[0]) || !std::isfinite(cb[1]) || !std::isfinite(cb[2])) return false;
    if (fabsf(cb[0]) > 100.0f || fabsf(cb[1]) > 100.0f || fabsf(cb[2]) > 100.0f) return false;
    return true;
}

// Find (or create) the slot of a camera class.
static int ModeIndex(const char* name)
{
    if (!name || !name[0]) return -1;
    AcquireSRWLockExclusive(&s_modeLock);
    int idx = -1;
    for (int i = 0; i < s_modeCount; i++)
        if (strcmp(s_modes[i].name, name) == 0) { idx = i; break; }
    if (idx < 0 && s_modeCount < kMaxModes)
    {
        idx = s_modeCount++;
        strncpy_s(s_modes[idx].name, sizeof(s_modes[idx].name), name, _TRUNCATE);
    }
    ReleaseSRWLockExclusive(&s_modeLock);
    return idx;
}

// ---------------------------------------------------------------------------
// Per-car camera base table (driver entries)
// ---------------------------------------------------------------------------
// The game's per-car camera base table also holds the driver-camera bases:
//   +0x2C  Hood    (x,y,z)
//   +0x3C  Cockpit (x,y,z)
//   +0x48  Dash    (x,y,z)
// The overlay locates this table once per car; we patch these entries to the
// edited absolute values so the game's own camera activation starts edited
// (no stock->edited jump) and prime the matching ModeState so the first
// compose does not treat the patched value as a new stock base.
struct DriverTableSlot { const char* mode; int floatIndex; };
static const DriverTableSlot kDriverTableSlots[] = {
    { "Hood",    11 },  // table + 0x2C
    { "Cockpit", 15 },  // table + 0x3C
    { "Dash",    18 },  // table + 0x48
};
static uintptr_t s_drvBaseTable = 0;
static char      s_drvBaseCar[64] = {0};
static char      s_drvPrimeCar[64] = {0};
static float     s_drvTableLast[kMaxModes][3] = {};

static bool DrvTableWritable(uintptr_t addr, size_t bytes)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery((void*)addr, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    if (!(mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)))
        return false;
    uintptr_t regStart = (uintptr_t)mbi.BaseAddress;
    uintptr_t regEnd = regStart + (uintptr_t)mbi.RegionSize;
    return addr >= regStart && addr + bytes <= regEnd;
}

// The XML bake the game will load for a mode (current locator - stock locator),
// same basis CaptureLoadedBake uses. Zero when there is no override/locator.
static bool GetModeXmlBake(const char* car, const char* mode, float out[3])
{
    out[0] = out[1] = out[2] = 0.0f;
    char loc[64] = {0};
    float cur[3] = {0}, stock[3] = {0};
    if (!ScannerClassLocator(mode, loc, sizeof(loc)) || !loc[0]) return false;
    if (!ScannerCurrentLocator(car, loc, cur) || !ScannerStockLocator(car, loc, stock))
        return false;
    out[0] = cur[0] - stock[0];
    out[1] = cur[1] - stock[1];
    out[2] = cur[2] - stock[2];
    return true;
}

int ScannerInstallDriverBaseTable(uintptr_t table, const char* car)
{
    if (!table || !car || !car[0]) return 0;
    if (!DrvTableWritable(table, 0x60))
    {
        SLog("driver table: address %p not writable, skipped\n", (void*)table);
        return 0;
    }
    const int nSlots = (int)(sizeof(kDriverTableSlots) / sizeof(kDriverTableSlots[0]));
    int mis[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
    float off[8][3] = {};
    float bake[8][3] = {};
    for (int k = 0; k < nSlots; k++)
    {
        const int mi = ModeIndex(kDriverTableSlots[k].mode);
        if (mi < 0) continue;
        mis[k] = mi;
        float ox = 0, oy = 0, oz = 0, tilt = 0;
        ScannerSettingsGet(car, kDriverTableSlots[k].mode, &ox, &oy, &oz, &tilt);
        off[k][0] = ox; off[k][1] = oy; off[k][2] = oz;
        if (!GetModeXmlBake(car, kDriverTableSlots[k].mode, bake[k]))
            bake[k][0] = bake[k][1] = bake[k][2] = 0.0f;
    }

    AcquireSRWLockExclusive(&s_modeLock);

    const bool newCar = (_stricmp(car, s_drvPrimeCar) != 0);
    if (newCar)
    {
        for (int i = 0; i < s_modeCount; i++)
        {
            s_modes[i].obj = nullptr;
            s_modes[i].seen = false;
            s_modes[i].written[0] = s_modes[i].written[1] = s_modes[i].written[2] = s_modes[i].written[3] = -1e30f;
        }
        memset(s_drvTableLast, 0, sizeof(s_drvTableLast));
        strcpy_s(s_drvPrimeCar, sizeof(s_drvPrimeCar), car);
    }
    s_drvBaseTable = table;
    strcpy_s(s_drvBaseCar, sizeof(s_drvBaseCar), car);

    int patched = 0;
    for (int k = 0; k < nSlots; k++)
    {
        const int mi = mis[k];
        if (mi < 0 || mi >= kMaxModes) continue;
        const int fi = kDriverTableSlots[k].floatIndex;
        volatile float* e = (volatile float*)(table + (uintptr_t)fi * 4);
        const float T[3] = { e[0], e[1], e[2] };
        if (!std::isfinite(T[0]) || !std::isfinite(T[1]) || !std::isfinite(T[2]) ||
            fabsf(T[0]) > 20.0f || fabsf(T[1]) > 20.0f || fabsf(T[2]) > 20.0f)
            continue;

        ModeState& st = s_modes[mi];
        const bool wasSeen = st.seen;
        if (!wasSeen)
        {
            // Prime from the table's pre-patch value so the first compose
            // (which will see the patched target) does not rebase to it.
            st.base[0] = T[0]; st.base[1] = T[1]; st.base[2] = T[2]; st.base[3] = 0.0f;
            st.seen = true;
        }
        float target[3] = {
            st.base[0] + off[k][0] - bake[k][0],
            st.base[1] + off[k][1] - bake[k][1],
            st.base[2] + off[k][2] - bake[k][2]
        };
        // Align the "last written" marker with the table target so the first
        // activation after this patch sees cur == written (no rebase).
        st.written[0] = target[0];
        st.written[1] = target[1];
        st.written[2] = target[2];
        st.written[3] = st.base[3];
        if (e[0] != target[0]) e[0] = target[0];
        if (e[1] != target[1]) e[1] = target[1];
        if (e[2] != target[2]) e[2] = target[2];
        s_drvTableLast[mi][0] = target[0];
        s_drvTableLast[mi][1] = target[1];
        s_drvTableLast[mi][2] = target[2];
        patched++;
        SLog("driver table: %s stock=(%.4f,%.4f,%.4f) off=(%.4f,%.4f,%.4f) bake=(%.4f,%.4f,%.4f) -> (%.4f,%.4f,%.4f)\n",
             kDriverTableSlots[k].mode,
             (double)T[0], (double)T[1], (double)T[2],
             (double)off[k][0], (double)off[k][1], (double)off[k][2],
             (double)bake[k][0], (double)bake[k][1], (double)bake[k][2],
             (double)target[0], (double)target[1], (double)target[2]);
    }
    ReleaseSRWLockExclusive(&s_modeLock);
    return patched;
}

void ScannerClearDriverBaseTable()
{
    s_drvBaseTable = 0;
    s_drvBaseCar[0] = 0;
}

static int DriverTableSlotIndex(const char* mode)
{
    if (!mode) return -1;
    for (const auto& slot : kDriverTableSlots)
        if (_stricmp(mode, slot.mode) == 0) return slot.floatIndex;
    return -1;
}

static bool CarHasSavedDriverEdits(const char* car)
{
    if (!car || !car[0]) return false;
    for (const auto& slot : kDriverTableSlots)
    {
        float ox = 0, oy = 0, oz = 0, tilt = 0;
        ScannerSettingsGet(car, slot.mode, &ox, &oy, &oz, &tilt);
        if (fabsf(ox) + fabsf(oy) + fabsf(oz) > 1e-6f) return true;
    }
    return false;
}

// If a car has saved driver offsets but no chase scan has found the per-car
// base table yet, ask overlay.cpp's scanner to locate it using this mode's
// stock base triplet (which sits at the mode's known table slot).
static void MaybeRequestDriverBaseTable(int mi, const char* car, const float base[3])
{
    if (s_drvBaseTable || mi < 0 || mi >= kMaxModes) return;
    // Also scan for cars with chase-only saved edits: their chase table slots
    // may be empty (game-computed rest), so the chase-triplet scan cannot find
    // the table, while the driver signature can.
    if (!CarHasSavedDriverEdits(car) && !OverlayChaseHasEdits()) return;
    const int slot = DriverTableSlotIndex(s_modes[mi].name);
    if (slot < 0) return;
    if (!std::isfinite(base[0]) || !std::isfinite(base[1]) || !std::isfinite(base[2])) return;
    static DWORD s_lastReq = 0;
    static char  s_lastCar[64] = {0};
    const DWORD now = GetTickCount();
    if (_stricmp(car, s_lastCar) == 0 && now - s_lastReq < 5000) return;
    strcpy_s(s_lastCar, sizeof(s_lastCar), car);
    s_lastReq = now;
    OverlayRequestDriverBaseTableScan(slot, base[0], base[1], base[2]);
}

// Keep the table entry in sync with the absolute value we want the camera to
// start at. Called from WriteModeOffset while s_modeLock is held.
static void UpdateDriverTableEntry(int mi, const char* car, const float v[3])
{
    if (!s_drvBaseTable || mi < 0 || mi >= kMaxModes) return;
    if (!car || _stricmp(car, s_drvBaseCar) != 0) return;
    int fi = -1;
    for (const auto& slot : kDriverTableSlots)
        if (_stricmp(s_modes[mi].name, slot.mode) == 0) { fi = slot.floatIndex; break; }
    if (fi < 0) return;
    const bool same = fabsf(s_drvTableLast[mi][0] - v[0]) <= 1e-6f &&
                      fabsf(s_drvTableLast[mi][1] - v[1]) <= 1e-6f &&
                      fabsf(s_drvTableLast[mi][2] - v[2]) <= 1e-6f;
    if (same) return;
    const uintptr_t addr = s_drvBaseTable + (uintptr_t)fi * 4;
    if (!DrvTableWritable(addr, 12))
    {
        SLog("driver table: entry %s no longer writable, clearing\n", s_modes[mi].name);
        s_drvBaseTable = 0;
        s_drvBaseCar[0] = 0;
        return;
    }
    volatile float* e = (volatile float*)addr;
    const bool ok =
        (fabsf(e[0] - s_drvTableLast[mi][0]) < 1e-3f || fabsf(e[0] - s_modes[mi].base[0]) < 1e-3f) &&
        (fabsf(e[1] - s_drvTableLast[mi][1]) < 1e-3f || fabsf(e[1] - s_modes[mi].base[1]) < 1e-3f) &&
        (fabsf(e[2] - s_drvTableLast[mi][2]) < 1e-3f || fabsf(e[2] - s_modes[mi].base[2]) < 1e-3f);
    if (!ok)
    {
        SLog("driver table: entry %s changed unexpectedly (%.4f,%.4f,%.4f), clearing\n",
             s_modes[mi].name, (double)e[0], (double)e[1], (double)e[2]);
        s_drvBaseTable = 0;
        s_drvBaseCar[0] = 0;
        return;
    }
    if (e[0] != v[0]) e[0] = v[0];
    if (e[1] != v[1]) e[1] = v[1];
    if (e[2] != v[2]) e[2] = v[2];
    s_drvTableLast[mi][0] = v[0];
    s_drvTableLast[mi][1] = v[1];
    s_drvTableLast[mi][2] = v[2];
}

// ---------------------------------------------------------------------------
// Per (car, camera mode) settings
// ---------------------------------------------------------------------------
// Two halves per camera:
//   - the user's half (the sliders) - what the player adjusted;
//   - the game's half (bx/by/bz) - what the car's XML override already bakes
//     in, so the live camera is written relative to it and the bake is not
//     applied twice.
// Keyed by car + camera class: one car has one cockpit camera, one hood
// camera, one bumper camera - each with its own position and its own saved
// adjustment.
struct ModeSettings
{
    float x = 0.0f, y = 0.0f, z = 0.0f, tilt = 0.0f;   // LIVE state applied to the camera
    float bx = 0.0f, by = 0.0f, bz = 0.0f;
    float bt = 0.0f;      // baked tilt (degrees) - what the last APPLY wrote
    bool  btValid = false; // false: legacy row written before tilt was baked (or an empty all-zero bake)
    float sx = 0.0f, sy = 0.0f, sz = 0.0f, st = 0.0f;   // last SAVED slider state (LOAD / resume)
    bool  savedValid = false;
};
static std::map<std::string, ModeSettings> s_settings;   // key: "<car>\t<mode>"
static std::atomic<unsigned long long> s_settingsGen{ 0 };
static std::atomic<unsigned long long> s_settingsSavedGen{ 0 };
static SRWLOCK s_setLock = SRWLOCK_INIT;

// The map key must be case-insensitive: the zip-claim path produces lowercase
// ("nis_silviaks_98") and the anchor-table path produces the table spelling
// ("NIS_SilviaKs_98"). Without this, the same car lands in the settings map
// as two separate entries and splits its memory.
static std::string SettingsKey(const char* car, const char* mode)
{
    std::string k;
    if (car) {
        for (size_t i = 0; car[i]; i++) {
            char c = car[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            k += c;
        }
    }
    k += '\t';
    if (mode && mode[0]) k += mode; else k += "Dash";
    return k;
}

// Pretty name for the panel: the table's spelling when it is a known car.
static const char* PrettyForCar(const char* name)
{
    return CanonicalAnchorName(name);
}

static char  s_car[64] = "?";
static char  s_lastCar[64] = "";   // last confirmed car, persisted across sessions
// Pending car from shader burst: requires two consecutive bursts of the same
// new car before switching, so another player's single car-stream event
// doesn't clobber the local player's car id.
static char  s_pendingCar[64] = "";
static int   s_pendingCount = 0;
static void SaveLastCar(const char* car);
static void LoadLastCar();
static std::atomic<bool> s_carCertain{ false };
static std::atomic<bool> s_cameraCarActive{ false };  // true when chase camera car ID is authoritative
// Once the shader-burst detector identifies the local player's car (its full
// material-shader set loads FIRST, before any other player's car streams in),
// that id is ground truth. The periodic locator-record scan frequently finds
// stale records of previously-driven cars in multiplayer and must not clobber
// a shader-burst result. The flag is cleared only when a driver camera truly
// rebinds to a different car (an even stronger signal).

static SRWLOCK s_carLock = SRWLOCK_INIT;
static std::atomic<uint32_t> s_carGen{ 0 };
static bool  s_disabled = false;

// Probe the (in-process) camera object. It's an interior cam when:
//   - "Driver\0" tag at +0x610,
//   - seat anchor is finite with small Y/Z,
//   - carBase is finite and small,
//   - and the seat X matches some known car (or the carBase is plausible).
bool ProbeCameraObject(void* obj, bool* seatMatched, char* carName, size_t carNameLen)
{
    if (seatMatched) *seatMatched = false;
    if (carName && carNameLen) carName[0] = 0;
        if (memcmp((char*)obj + kOffDriverTag, "Driver", 7) != 0) return false;

    float seat[4] = {0,0,0,0};
    memcpy(seat, (char*)obj + kOffSeat, sizeof(seat));
    if (!std::isfinite(seat[0]) || !std::isfinite(seat[1]) || !std::isfinite(seat[2])) return false;
    if (seat[1] == 0.0f || seat[2] == 0.0f) return false;

    float cb[4] = {0,0,0,0};
    memcpy(cb, (char*)obj + kOffCarBase, sizeof(cb));
    if (!std::isfinite(cb[0]) || !std::isfinite(cb[1]) || !std::isfinite(cb[2])) return false;
    if (fabsf(cb[0]) > 5.0f || fabsf(cb[1]) > 5.0f || fabsf(cb[2]) > 5.0f) return false;

    const char* matched = ResolveCar(FloatBits(seat[0]), seat[1], seat[2], nullptr);
    if (matched && seat[1] > -0.6f && seat[1] < 2.5f && fabsf(seat[2]) > 1e-6f)
    {
        if (seatMatched) *seatMatched = true;
        if (carName && carNameLen) strncpy_s(carName, carNameLen, matched, _TRUNCATE);
    }
    bool seatOk = (std::fabs(seat[0]) > 1e-4f || std::fabs(seat[1]) > 1e-4f || std::fabs(seat[2]) > 1e-4f);
    bool baseOk = (std::fabs(cb[0]) > 1e-6f || std::fabs(cb[1]) > 1e-6f || std::fabs(cb[2]) > 1e-6f);
    if (!seatOk && !baseOk) return false;
    if (seatMatched && *seatMatched) return true;
    return baseOk;
}


static bool ProbeAndLock(void* obj)
{
    if (s_camLocked)
    {
        void* cur = s_camObj.load();
        if (cur == obj) return true;
    }
    bool seatMatch = false;
    char name[64];
    if (!ProbeCameraObject(obj, &seatMatch, name, sizeof(name)))
        return false;

    s_camObj.store(obj);
    s_camLocked = true;

    float seat[4] = {0,0,0,0};
    memcpy(seat, (char*)obj + kOffSeat, sizeof(seat));
    float cb[4] = {0,0,0,0};
    memcpy(cb, (char*)obj + kOffCarBase, sizeof(cb));
    memcpy(s_seatBase, seat, sizeof(s_seatBase));
    s_seatBaseHave = true;

    SLog("scanner: LIVE camera t=%lu at %p  tentative=%s  seat=(%.4f, %.4f, %.4f)  carBase=(%.4f, %.4f, %.4f)\n",
         (unsigned long)GetTickCount(), (void*)obj, seatMatch ? name : "(no seat match)",
         seat[0], seat[1], seat[2],
         cb[0], cb[1], cb[2]);
    return true;
}

// The car whose numbers apply to the camera being composed right now.
//
// While a car swap is in flight the file hook already knows which car is
// coming, but the camera is still bound to the OUTGOING car - so the
// INCOMING car's numbers are used instead. Feeding the renderer the new
// car's values before the player is actually in the car is what removes the
// jump when the camera changes over.
//
// The incoming car is only trusted while the camera is NOT yet editable: as
// soon as the new car is confirmed, the normal path takes over again.
static void ResolveActiveCar(char* out, size_t cap, bool* incoming)
{
    if (out && cap) out[0] = 0;
    if (incoming) *incoming = false;

    char inc[64] = {0};
    GetIncomingCar(inc, sizeof(inc));
    if (inc[0] && strcmp(inc, "?") != 0 && !s_camEditable.load())
    {
        if (out) strncpy_s(out, cap, inc, _TRUNCATE);
        if (incoming) *incoming = true;
        return;
    }
    ScannerCarIdTo(out, cap);
}

// Write the user's offset for (car, mode) into the camera object.
//
//   out = the game's own base + the user's offset - the game's baked part
//
// The base is re-read every time and is only trusted while the game has not
// overwritten our last write. The moment it DOES overwrite it, the game
// re-seeded the camera - that is the car change - and picking the new base
// up here is what keeps the camera from jumping.
static bool WriteModeOffset(ModeState& st, void* obj,
                             float ox, float oy, float oz,
                             float bx, float by, float bz,
                             bool allowEarly, int mi, const char* car)
{
    if (!obj) return false;
    float cur[4] = {0,0,0,0};
    memcpy(cur, (char*)obj + kOffCarBase, sizeof(cur));
    if (!std::isfinite(cur[0]) || !std::isfinite(cur[1]) || !std::isfinite(cur[2])) return false;

    const bool gameOverwrote =
        fabsf(cur[0] - st.written[0]) > 1e-4f ||
        fabsf(cur[1] - st.written[1]) > 1e-4f ||
        fabsf(cur[2] - st.written[2]) > 1e-4f;
    const bool rebased = (!st.seen || gameOverwrote);
    if (rebased)
    {
        memcpy(st.base, cur, sizeof(st.base));
        st.seen = true;
    }

    // Only write a camera that is confirmed bound to the current car. The old
    // "early feed" exception wrote into a camera that had just re-seeded, but
    // the re-seed value can be a transient (0,0,0), which was captured into
    // st.base and then written back - zeroing the camera's offset and moving
    // the follow cam. The editable flag (20 ms worker cadence) is one way to
    // be sure; the other is an event-based allow from the caller passed as
    // allowEarly: anchor-certain identity resolved at this very compose, or
    // the incoming-car token. Event allows are same-frame, so a camera
    // switch shows no stock flash while waiting for the worker cadence.
    if (!allowEarly && !s_camEditable.load()) return false;

    // Subtract the XML bake ONLY when the game actually has it loaded (a bind
    // happened after it was written). Subtracting an unloaded bake cancelled
    // the user's offset exactly (offset == baked -> out == base); never
    // subtracting a loaded one double-applies it.
    (void)bx; (void)by; (void)bz;
    const float ebx = s_loadedBakeValid ? s_loadedBake[0] : 0.0f;
    const float eby = s_loadedBakeValid ? s_loadedBake[1] : 0.0f;
    const float ebz = s_loadedBakeValid ? s_loadedBake[2] : 0.0f;
    float out[4];
    out[0] = st.base[0] + ox - ebx;
    out[1] = st.base[1] + oy - eby;
    out[2] = st.base[2] + oz - ebz;
    out[3] = st.base[3];
    const bool changed = fabsf(out[0] - cur[0]) > 1e-7f ||
                         fabsf(out[1] - cur[1]) > 1e-7f ||
                         fabsf(out[2] - cur[2]) > 1e-7f ||
                         fabsf(out[3] - cur[3]) > 1e-7f;
    if (changed)
    {
        // Diagnostic: log only when we actually CHANGE the camera (throttled).
        static DWORD s_dbgAt = 0;
        if (GetTickCount() - s_dbgAt > 1000)
        {
            s_dbgAt = GetTickCount();
            SLog("driver write: cur=(%.4f,%.4f,%.4f) -> out=(%.4f,%.4f,%.4f) off=(%.4f,%.4f,%.4f) bake=(%.4f,%.4f,%.4f)\n",
                 (double)cur[0], (double)cur[1], (double)cur[2],
                 (double)out[0], (double)out[1], (double)out[2],
                 (double)ox, (double)oy, (double)oz,
                 (double)ebx, (double)eby, (double)ebz);
        }
        memcpy((char*)obj + kOffCarBase, out, sizeof(out));
        UpdateDriverTableEntry(mi, car, out);
    }
    // Always refresh our last-written marker (after a game re-seed base=cur,
    // out may equal cur while the marker is still the old value).
    memcpy(st.written, out, sizeof(st.written));
    return changed;
}

// Remove a bake the game has already loaded from the live camera, so RESET
// really returns to stock (the XML restore alone does not change memory).
void ScannerSnapToStock()
{
    void* obj = s_camObj.load();
    const int mi = obj ? ModeIndex(s_activeMode) : -1;

    if (s_loadedBakeValid && obj && mi >= 0)
    {
        float bx = s_loadedBake[0], by = s_loadedBake[1], bz = s_loadedBake[2];
        ModeState& st = s_modes[mi];
        if (bx != 0 || by != 0 || bz != 0)
        {
            st.base[0] -= bx; st.base[1] -= by; st.base[2] -= bz;
            SLog("scanner: removed loaded bake %.4f %.4f %.4f from the live camera\n",
                 (double)bx, (double)by, (double)bz);
        }
        float out[4] = { st.base[0], st.base[1], st.base[2], st.base[3] };
        memcpy((char*)obj + kOffCarBase, out, sizeof(out));
        memcpy(st.written, out, sizeof(st.written));
    }
    s_loadedBakeValid = false;
    // The next bind must re-capture: RESET restored the XML to stock, so the
    // value the game had loaded is gone from both the file and the live camera.
    s_bakeCapObj = nullptr;
    s_bakeCapCar[0] = 0;
    s_bakeCapMode[0] = 0;

    // Forget every assumption about the camera base: the next compose re-reads
    // it from the game. A RESET must leave nothing of ours behind.
    AcquireSRWLockExclusive(&s_modeLock);
    for (int i = 0; i < s_modeCount; i++)
    {
        s_modes[i].seen = false;
        s_modes[i].written[0] = s_modes[i].written[1] = s_modes[i].written[2] = -1e30f;
    }
    ReleaseSRWLockExclusive(&s_modeLock);
}

// What the game actually loaded for this camera at its last bind: the loose
// override XML (if any) minus the stock locator. Cached per bind object so
// the compose path stays I/O-free. APPLY rewrites the XML while the game
// keeps the OLD bake in memory, so the cache must NOT follow the file until
// the car/camera binds again - that is exactly why it is keyed on the live
// camera object.
static void CaptureLoadedBake(void* obj, const char* car, const char* mode, int mi)
{
    if (obj == s_bakeCapObj && strcmp(car, s_bakeCapCar) == 0 &&
        strcmp(mode, s_bakeCapMode) == 0)
        return;
    strcpy_s(s_bakeCapCar, sizeof(s_bakeCapCar), car);
    strcpy_s(s_bakeCapMode, sizeof(s_bakeCapMode), mode);
    s_bakeCapObj = obj;

    float bake[3] = { 0.0f, 0.0f, 0.0f };
    char loc[64] = {0};
    float cur[3] = {0,0,0}, stock[3] = {0,0,0};
    if (ScannerClassLocator(mode, loc, sizeof(loc)) &&
        ScannerCurrentLocator(car, loc, cur) &&
        ScannerStockLocator(car, loc, stock))
    {
        bake[0] = cur[0] - stock[0];
        bake[1] = cur[1] - stock[1];
        bake[2] = cur[2] - stock[2];
        if (fabsf(bake[0]) + fabsf(bake[1]) + fabsf(bake[2]) > 1e-5f)
            SLog("scanner: loaded bake for %s [%s] loc=%s bake=(%.4f,%.4f,%.4f)\n",
                 car, mode, loc, (double)bake[0], (double)bake[1], (double)bake[2]);
    }
    memcpy(s_loadedBake, bake, sizeof(s_loadedBake));
    s_loadedBakeValid = true;
    memcpy(s_modeBakeLoaded[mi], bake, sizeof(bake));
}

// Per-thread cache of the active (car, mode) settings so the per-compose hot
// path does not build std::string keys and lock the settings map every frame.
// Invalidated by s_settingsGen (any settings or bake change increments it).
struct DrvSettingsCache
{
    char car[64];
    char mode[32];
    unsigned long long gen;
    float ox, oy, oz, tilt;
    float bx, by, bz;
    bool valid;
};
static thread_local DrvSettingsCache s_drvSetCache = {};

static void GetDriverSettingsCached(const char* car, const char* mode,
                                    float* ox, float* oy, float* oz, float* tilt,
                                    float* bx, float* by, float* bz)
{
    const unsigned long long gen = s_settingsGen.load(std::memory_order_acquire);
    DrvSettingsCache& c = s_drvSetCache;
    if (!c.valid || c.gen != gen || strcmp(c.car, car) != 0 || strcmp(c.mode, mode) != 0)
    {
        c.ox = c.oy = c.oz = c.tilt = 0.0f;
        c.bx = c.by = c.bz = 0.0f;
        ScannerSettingsGet(car, mode, &c.ox, &c.oy, &c.oz, &c.tilt);
        ScannerSettingsBakedGet(car, mode, &c.bx, &c.by, &c.bz, nullptr, nullptr);
        strncpy_s(c.car, sizeof(c.car), car, _TRUNCATE);
        strncpy_s(c.mode, sizeof(c.mode), mode, _TRUNCATE);
        c.gen = gen;
        c.valid = true;
    }
    if (ox) *ox = c.ox;
    if (oy) *oy = c.oy;
    if (oz) *oz = c.oz;
    if (tilt) *tilt = c.tilt;
    if (bx) *bx = c.bx;
    if (by) *by = c.by;
    if (bz) *bz = c.bz;
}

// Apply (car, mode) offsets to a driver camera object: bind-bake capture,
// settings lookup, locked WriteModeOffset. Called only from the compose
// hook (SetCameraObject) - see the no-spin-writer note below DriverWriter-
// Thread's former site.
static void ApplyDriverOffsets(void* obj, const char* car, const char* mode, bool allowWrite)
{
    const int mi = ModeIndex(mode);
    if (mi < 0 || !obj || !car || !car[0] || !mode || !mode[0]) return;

    // The game may have LOADED a baked XML override for this car (persistent
    // bakes). Capture what it actually loaded once per bind: every absolute
    // write below is made relative to it, so the bake is applied exactly once
    // (by the game) and the sliders move relative to it.
    CaptureLoadedBake(obj, car, mode, mi);

    float ox = 0.0f, oy = 0.0f, oz = 0.0f, tilt = 0.0f;
    float bx = 0.0f, by = 0.0f, bz = 0.0f;
    GetDriverSettingsCached(car, mode, &ox, &oy, &oz, &tilt, &bx, &by, &bz);

    AcquireSRWLockExclusive(&s_modeLock);
    if (strcmp(s_activeMode, mode) != 0)
    {
        strncpy_s(s_activeMode, sizeof(s_activeMode), mode, _TRUNCATE);
        s_modeGen.fetch_add(1, std::memory_order_release);
    }
    s_modes[mi].obj = obj;
    WriteModeOffset(s_modes[mi], obj, ox, oy, oz, bx, by, bz, allowWrite, mi, car);
    MaybeRequestDriverBaseTable(mi, car, s_modes[mi].base);
    ReleaseSRWLockExclusive(&s_modeLock);
}
// Inactive-object field holder: keeps non-active driver camera objects'
// fields at their absolute edited values (learned base + offset, NO bake
// subtraction - the table is stock so bases contain no bake). The game
// snapshots the incoming camera at switch initiation from its fields, so
// inactive objects must already hold edited values or the switch flashes
// stock. Polls at 3 ms (well below a frame, but a third of the wakeups the
// 1 ms poll cost) and writes ONLY on mismatch (no spin burn, no adoption
// feedback - targets are absolute). Gen-guarded: cached objects are cleared
// when the car changes.
static DWORD WINAPI DriverHoldThread(LPVOID)
{
    uint32_t holdGen = 0;
    while (!s_disabled)
    {
        // Once the per-car camera base table is located and patched, the game
        // seeds every driver camera from the edited table entry at activation.
        // Holding inactive objects from this thread is no longer needed; skip
        // the 3 ms polling so it costs ~nothing while the table is active.
        if (s_drvBaseTable)
        {
            Sleep(200);
            continue;
        }
        void* obj = s_camObj.load();
        bool fresh = obj && s_camLocked &&
                     (GetTickCount() - s_lastHookTick.load(std::memory_order_relaxed)) < 100;
        if (!fresh) { Sleep(16); continue; }

        const uint32_t gen = ScannerCarGen();
        if (gen != holdGen)
        {
            holdGen = gen;
                    AcquireSRWLockExclusive(&s_modeLock);
            for (int i = 0; i < s_modeCount; i++) s_modes[i].obj = nullptr;
            ReleaseSRWLockExclusive(&s_modeLock);
            continue;
        }

        char mode[32] = {0};
        ScannerReadCameraMode(obj, mode, sizeof(mode));
        char car[64] = {0};
        bool incoming = false;
        ResolveActiveCar(car, sizeof(car), &incoming);
        if (!car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0 ||
            !(incoming || s_carCertain.load()))
        {
            Sleep(16);
            continue;
        }

        const int activeMi = ModeIndex(mode);
        const int n = s_modeCount;
        for (int i = 0; i < n; i++)
        {
            if (i == activeMi) continue;
            void* o2 = s_modes[i].obj;
            if (!o2 || !s_modes[i].seen) continue;
            float ox = 0, oy = 0, oz = 0, tilt = 0;
            ScannerSettingsGet(car, s_modes[i].name, &ox, &oy, &oz, &tilt);
            if (ox == 0.0f && oy == 0.0f && oz == 0.0f) continue;
            float target[3] = { s_modes[i].base[0] + ox - s_modeBakeLoaded[i][0],
                                s_modes[i].base[1] + oy - s_modeBakeLoaded[i][1],
                                s_modes[i].base[2] + oz - s_modeBakeLoaded[i][2] };
            float cur[3] = {0,0,0};
            memcpy(cur, (char*)o2 + kOffCarBase, sizeof(cur));
            if (cur[0] != target[0] || cur[1] != target[1] || cur[2] != target[2])
                memcpy((char*)o2 + kOffCarBase, target, sizeof(target));
        }
        Sleep(3);
    }
    return 0;
}

static bool CamReadPtr(const void* p, void* dst, size_t n)
{
    if (!p || IsBadReadPtr(p, n)) return false;
    memcpy(dst, p, n);
    return true;
}

// Read the car id the game bound to this camera object. A camera's +0x48
// points at its binding object, whose +0x290 is an MSVC std::string holding
// the car file id (e.g. "NIS_SilviaKs_94"). This is the game's own
// camera->vehicle binding (the chase reader uses the same +0x290 string), and
// driver cameras carry it while composed, so it identifies the car exactly in
// driver views as well - on every PC, with no per-car anchor table.
static bool ReadCameraBoundCarId(void* obj, char* out, size_t cap)
{
    if (!out || cap == 0) return false;
    out[0] = 0;
    if (!obj) return false;
    uintptr_t bind = 0;
    if (!CamReadPtr((const char*)obj + 0x48, &bind, sizeof(bind)) || bind < 0x10000) return false;
    uintptr_t strObj = 0;
    if (!CamReadPtr((const char*)(uintptr_t)bind + 0x290, &strObj, sizeof(strObj)) || strObj < 0x10000)
        return false;
    unsigned char st[32] = {};
    if (!CamReadPtr((const void*)strObj, st, sizeof(st))) return false;
    uintptr_t sz = 0, capv = 0;
    memcpy(&sz, st + 0x10, 8);
    memcpy(&capv, st + 0x18, 8);
    if (sz < 8 || sz > 31) return false;
    char buf[32] = {};
    if (capv <= 15)
    {
        if (sz > 15) return false;
        memcpy(buf, st, (size_t)sz);
    }
    else
    {
        uintptr_t data = 0;
        memcpy(&data, st, 8);
        if (data < 0x10000) return false;
        if (!CamReadPtr((const void*)data, buf, (size_t)sz)) return false;
    }
    buf[sz] = 0;
    // Validate the xxx_..._dd shape, same rule as the chase camera reader.
    size_t u1 = std::string::npos, u2 = std::string::npos;
    for (size_t i = 0; i < sz; i++)
        if (buf[i] == '_') { if (u1 == std::string::npos) u1 = i; u2 = i; }
    if (u1 < 2 || u1 > 4 || u2 == u1 || sz - u2 != 3) return false;
    if (!isdigit((unsigned char)buf[u2 + 1]) || !isdigit((unsigned char)buf[u2 + 2])) return false;
    for (size_t i = 0; i < sz; i++)
        if (!(isalnum((unsigned char)buf[i]) || buf[i] == '_')) return false;
    strncpy_s(out, cap, buf, _TRUNCATE);
    return true;
}

void SetCameraObject(void* obj)
{
    char mode[32] = {0};
    ScannerReadCameraMode(obj, mode, sizeof(mode));
    ScannerSetCameraObjectEx(obj, mode);
}

void ScannerSetCameraObjectEx(void* obj, const char* modeIn)
{
    s_lastHookTick.store(GetTickCount(), std::memory_order_relaxed);

    // Which camera class is this? The hook caches this per object; direct
    // callers fall back to reading the class tag.
    char mode[32] = {0};
    if (modeIn && modeIn[0]) strncpy_s(mode, sizeof(mode), modeIn, _TRUNCATE);
    else ScannerReadCameraMode(obj, mode, sizeof(mode));
    bool anchorCertain = false;

    // The game's own camera->vehicle binding is authoritative identity in every
    // view (including a driver view before any chase view has been entered).
    // Only the interior Driver cameras carry this binding.
    const bool interiorMode = (strcmp(mode, "Dash") == 0 || strcmp(mode, "Cockpit") == 0);
    char boundId[48] = {0};
    bool haveBoundId = false;
    if (interiorMode)
    {
        haveBoundId = ReadCameraBoundCarId(obj, boundId, sizeof(boundId));
        if (haveBoundId) ScannerNoteBoundCarId(boundId);
    }

    // The interior cameras (Dash and Cockpit, both tagged "Driver" by the
    // game) carry the seat anchor that identifies the car. Other classes come
    // and go with the view. This anchor is the authoritative car identity in
    // driver views: it changes the instant the new car's camera composes after
    // a swap, so it is re-evaluated on every compose (the log line is still
    // throttled to anchor changes). Once an anchor has been resolved as certain
    // for this object, the unchanged hot path skips the map lookup entirely.
    {
        float sx=0,sy=0,sz=0;
        memcpy(&sx,(char*)obj+kOffSeat,4);
        memcpy(&sy,(char*)obj+kOffSeat+4,4);
        memcpy(&sz,(char*)obj+kOffSeat+8,4);
        if (std::isfinite(sx) && std::isfinite(sy) && std::isfinite(sz) &&
            fabsf(sx)>0.05f && fabsf(sx)<1.0f && sy>0.3f && sy<2.5f &&
            fabsf(sz)>0.02f && fabsf(sz)<1.6f)
        {
            const uint32_t bits = FloatBits(sx);
            static void* s_lastAnchorObj = nullptr;
            static uint32_t s_lastAnchorBits = 0;
            static float s_lastAnchorY = 0, s_lastAnchorZ = 0;
            static bool s_lastAnchorCertain = false;
            const bool sameAnchor =
                obj == s_lastAnchorObj && bits == s_lastAnchorBits &&
                fabsf(sy - s_lastAnchorY) <= 1e-4f && fabsf(sz - s_lastAnchorZ) <= 1e-4f;
            if (sameAnchor && s_lastAnchorCertain)
            {
                anchorCertain = true;
            }
            else
            {
                bool certain = false;
                const char* matched = ResolveCar(bits, sy, sz, &certain);
                // A tie-break corroborated by the camera binding (s_bindCar, set
                // from ScannerSetCarFromToken above) is two independent signals
                // agreeing. Learn this PC's live eye anchor for the car so future
                // composes resolve it directly from the anchor as well.
                if (matched && !certain && s_bindCar[0] &&
                    _stricmp(matched, s_bindCar) == 0)
                {
                    certain = true;
                    LearnAnchor(bits, sy, sz, matched);
                }
                if (!sameAnchor)
                {
                    SLog("scanner: ANCHOR compose '%s' tag='%.10s' seat=(%.5f,%.5f,%.5f) -> %s%s\n",
                         mode, (const char*)obj+kOffDriverTag, sx,sy,sz,
                         matched ? matched : "(no match)", certain ? "" : " (tie-break)");
                }
                s_lastAnchorObj = obj; s_lastAnchorBits = bits;
                s_lastAnchorY = sy; s_lastAnchorZ = sz;
                s_lastAnchorCertain = (matched && certain);
                // Only an UNAMBIGUOUS anchor may name the car. Tie-breaks are
                // what made the old identity flip between cars.
                if (matched && certain)
                {
                    anchorCertain = true;
                    // In a chase view the chase camera's own car-id binding is
                    // authoritative (ScannerSetCarFromAnchor also guards this).
                    if (!ScannerCameraCarActive())
                        ScannerSetCarFromAnchor(bits, sy, sz);
                }
            }
        }
    }
    if (haveBoundId) anchorCertain = true;

    // The interior cameras (Dash and Cockpit, both tagged "Driver" by the
    // game) carry the seat anchor that identifies the car. Other classes come
    // and go with the view.
    ProbeAndLock(obj);

    const int mi = ModeIndex(mode);
    if (mi < 0) return;

    // Which car do the numbers belong to?
    char car[64] = {0};
    bool incoming = false;
    ResolveActiveCar(car, sizeof(car), &incoming);
    const bool allowEv = incoming || anchorCertain || s_carCertain.load();
    // Switch-entry diagnostic: capture the "before" fields only when this is a
    // newly composed camera object, not on every frame.
    static void* s_entryObj = nullptr;
    const bool newEntry = (obj != s_entryObj);
    float fieldBefore[4] = {0,0,0,0};
    if (newEntry)
    {
        s_entryObj = obj;
        memcpy(fieldBefore, (char*)obj + kOffCarBase, sizeof(fieldBefore));
    }
    ApplyDriverOffsets(obj, car, mode, allowEv);
    if (newEntry)
    {
        float fa[4] = {0,0,0,0};
        memcpy(fa, (char*)obj + kOffCarBase, sizeof(fa));
        SLog("scanner: driver entry obj=%p mode=%s car=%s incoming=%d anchorCertain=%d carCertain=%d editable=%d allow=%d fieldBefore=(%.4f,%.4f,%.4f) fieldAfter=(%.4f,%.4f,%.4f)\n",
             obj, mode, car, (int)incoming, (int)anchorCertain,
             (int)s_carCertain.load(), (int)s_camEditable.load(), (int)allowEv,
             (double)fieldBefore[0], (double)fieldBefore[1], (double)fieldBefore[2],
             (double)fa[0], (double)fa[1], (double)fa[2]);
    }
}
// --- car re-identification (runs at ~1 Hz from a worker thread) ---
static void RefreshCarIdentity()
{
    // DISABLED: the seat-anchor tie-break resolves to the wrong car (multiple
    // cars share the same anchor X), and it fought the authoritative sources
    // causing the footer to flip between cars. Car identity now comes solely
    // from the live driver seat anchor (SetCameraObject) and the chase
    // camera's own car-id binding (overlay.cpp ReadChaseCameraCar).
    return;
    void* obj = s_camObj.load();
    if (!obj) return;

    const char* tag = (const char*)obj + kOffDriverTag;
    bool isDriver = (memcmp(tag, "Driver", 7) == 0);

    // Chase/Hood/Bumper cameras compose in external views but carry no seat
    // anchor (it is zeroed). Only the player's car has cameras, so a composed
    // chase camera is proof of which car the player is in. Use the zip claim
    // (armed on chase activation, captures the first non-traffic zip that
    // loads - the player's car, which loads before any other player's car
    // streams in) as the car id. The shader-burst locator lock blocks the
    // stale locator-record scan from clobbering this.
    if (!isDriver)
    {
        if (s_bindCar[0])
        {
            const char* carName = PrettyForCar(s_bindCar);
            if (strcmp(s_car, carName) != 0)
            {
                SLog("scanner: camera '%s' -> %s\n", tag, carName);
                strcpy_s(s_car, sizeof(s_car), carName);
                SaveLastCar(carName);
                s_carCertain.store(true);
                s_carGen.fetch_add(1, std::memory_order_release);
            }
        }
                return;
    }

    // Driver (cockpit) camera: seat anchor identifies the car.
    float seat[4] = {0,0,0,0};
    memcpy(seat, (char*)obj + kOffSeat, sizeof(seat));
    if (!std::isfinite(seat[0]) || !std::isfinite(seat[1]) || !std::isfinite(seat[2])) return;
    if (seat[1] == 0.0f || seat[2] == 0.0f) return;

    // Identity precedence (highest first):
    //   1. the file-hook claim - the exact zip the game opened for this car;
    //   2. a loose-override folder name;
    //   3. a learned anchor triple;
    //   4. a catalog certain match;
    //   5. a catalog tie-break (uncertain) or "(unknown)".
    // A claim is only retired when the anchor agrees with it (or a new claim
    // supersedes it) - an ambiguous anchor match NEVER displaces it.
    uint32_t bits = FloatBits(seat[0]);
    bool certain = false;
    const char* matched = ResolveCar(bits, seat[1], seat[2], &certain);
    if (!matched)
    {
        matched = ScannerLooseOverride(bits, seat[0]);
        if (matched) certain = true;
    }
    bool fromClaim = false;
    if (matched && !certain && s_fileHookIdentity[0] &&
        _stricmp(matched, s_fileHookIdentity) != 0)
    {
        // catalog tie-break disagrees with a ground-truth zip claim - the
        // claim wins. (This is the common case: many cars share the X axis.)
        SLog("scanner: anchor tie-break %s overruled by incoming-car claim %s\n", matched, s_fileHookIdentity);
        matched = s_fileHookIdentity;
        certain = true;
        fromClaim = true;
    }
    else if (!matched && s_fileHookIdentity[0])
    {
        // the out-of-car file-hook claimed the incoming car by its zip, and the
        // camera just rebound but our anchor tables cannot name it (suspension
        // tuning / catalog miss). The claim is the best evidence we have.
        matched = s_fileHookIdentity;
        certain = true;
        fromClaim = true;
    }
    else if (matched && s_fileHookIdentity[0] && _stricmp(matched, s_fileHookIdentity) == 0)
    {
        // the anchor agrees with the claim - the claim is proven, retire it
        s_fileHookIdentity[0] = 0;
        SetIncomingCar(nullptr);
    }
    // Ground truth for the CURRENT camera is the zip the game opened for it -
    // if an uncertain anchor match disagrees with that, the zip wins. Only a
    // match we are certain about can overrule the zip (a real anchor hit on a
    // unique seat, possible after a game update re-measures everything).
    if (matched && !certain && s_bindCar[0] && _stricmp(matched, s_bindCar) != 0)
    {
        matched = s_bindCar;
        certain = true;
    }
    if (!matched && s_bindCar[0])
    {
        matched = s_bindCar;
        certain = true;
    }
    else if (matched && !certain && s_bindCar[0] && _stricmp(matched, s_bindCar) == 0)
    {
        // The tie-break resolved to the same car the game opened a zip for
        // right before composing the camera - the zip corroborates the anchor.
        // Two independent signals agreeing is proof, not a guess.
        certain = true;
    }
    char name[64] = "(unknown)";
    if (matched && seat[1] > -0.6f && seat[1] < 2.5f &&
        fabsf(seat[2]) > 1e-6f && seat[2] > -1.6f && seat[2] < 1.6f)
        strcpy_s(name, sizeof(name), PrettyForCar(matched));

    if (certain && strcmp(name, "(unknown)") != 0 && strcmp(name, "?") != 0)
    {
        // learned from any certain path (zip claim, bind evidence, anchor
        // pin) - this is ground truth about THIS camera, so persist it and
        // make the bind evidence sticky so a freeroam swap can never revert
        // to a stale boot identity.
        LearnAnchor(bits, seat[1], seat[2], name);
        strcpy_s(s_bindCar, sizeof(s_bindCar), name);
    }
    else if (fromClaim && strcmp(name, "(unknown)") != 0)
    {
        LearnAnchor(bits, seat[1], seat[2], name);
        s_fileHookIdentity[0] = 0;
    }

    static float  pendX = 0.0f, pendY = 0.0f, pendZ = 0.0f;
    static char   pendName[64] = {0};
    static bool   pendValid = false;

    bool same = pendValid &&
                FloatBits(pendX) == bits &&
                fabsf(pendY - seat[1]) < 1e-3f &&
                fabsf(pendZ - seat[2]) < 1e-3f &&
                strcmp(pendName, name) == 0;

    if (strcmp(name, s_car) == 0)
    {
        // Certainty is sticky: once any certain-anchor match or zip-claim has
        // proved this car, the next anchor pass cannot un-prove it. The only
        // way back to "?" is an actual identity flip to "?" / "(unknown)".
        if (s_carCertain.load() && strcmp(name, "?") != 0 && strcmp(name, "(unknown)") != 0)
            certain = true;
        pendValid = false;
        s_carCertain.store(certain);
        return;
    }
    if (!same)
    {
        pendValid = true;
        pendX = seat[0]; pendY = seat[1]; pendZ = seat[2];
        strncpy_s(pendName, sizeof(pendName), name, _TRUNCATE);
        return;
    }
    pendValid = false;

    // A failed anchor read must never erase a car we already know: this is
    // what flipped a correctly identified car to "(unknown)" and left it
    // stuck there. Only a real car name may replace the current one.
    if (strcmp(name, "(unknown)") == 0 || strcmp(name, "?") == 0)
    {
        pendValid = false;
        return;
    }

    SLog("scanner: car changed: %s -> %s%s   [anchor %.6f, %.6f, %.6f  bits 0x%08x 0x%08x 0x%08x]\n",
         s_car, name, certain ? "" : " (tie-break)",
         (double)seat[0], (double)seat[1], (double)seat[2],
         bits, FloatBits(seat[1]), FloatBits(seat[2]));
    strcpy_s(s_car, sizeof(s_car), name);
    if (certain) SaveLastCar(name);
    s_carCertain.store(certain);
    s_carGen.fetch_add(1, std::memory_order_release);
}

static bool CameraSeatValid()
{
    if (!s_camLocked.load()) return false;
    void* obj = s_camObj.load();
    if (!obj) return false;
        if (memcmp((char*)obj + kOffDriverTag, "Driver", 7) != 0) return false;
    float seat[4] = {0,0,0,0};
    memcpy(seat, (char*)obj + kOffSeat, sizeof(seat));
    if (!std::isfinite(seat[0]) || !std::isfinite(seat[1]) || !std::isfinite(seat[2])) return false;
    if (seat[1] == 0.0f || seat[2] == 0.0f) return false;
    return true;
}

// Out-of-car state, or which flavour of it.
//   0 = LOADING - the camera is blanked while the game rebinds it (race load)
//   1 = CAR     - cockpit camera is valid and being composed right now
//   2 = GARAGE  - cockpit camera is still cached but not being composed
//                 (pause menu / garage / any out-of-car dwell). The seat
//                 anchor still identifies the car, so the name is stale but
//                 the object is real - the sliders lock exactly like LOADING.
static int ScannerMode()
{
    if (!CameraSeatValid()) return 0;
    DWORD ago = GetTickCount() - s_lastHookTick.load(std::memory_order_relaxed);
    return (ago > 1200) ? 2 : 1;
}

static bool ComputeCamInCar()
{
    return ScannerMode() == 1;
}

static void UpdateCamState()
{
    bool inCar = ComputeCamInCar();
    static bool s_prevInCar = false;
    if (inCar != s_prevInCar)
    {
        static bool s_hookInstalled = false;
        if (!s_hookInstalled && inCar)
        {
            // The ntdll file hooks are NOT installed anymore. Their identity
            // outputs have no consumer left: the driver seat anchor and the
            // chase camera's own car-id binding are the only identity sources,
            // and the one reader of FileHookLastNonTrafficCar discards it. The
            // hooks added string processing to every file open in the process
            // for nothing. The FileHook* entry points stay as harmless flag
            // setters; nothing reads those flags when the hook is absent.
            s_hookInstalled = true;
            SLog("scanner: file hook disabled (identity from seat anchor + chase binding)\n");
        }
        s_prevInCar = inCar;
        SLog("scanner: inCar %s t=%lu\n", inCar ? "0 -> 1" : "1 -> 0", (unsigned long)GetTickCount());
    }

    int mode = ScannerMode();
    static int s_prevMode = -1;
    if (mode != s_prevMode)
    {
        s_prevMode = mode;
        if (mode == 2)
        {
            FileHookArmIncoming(false);
            SLog("scanner: garage/dwell (cockpit camera cached, not composed)\n");
        }
        else if (mode == 1)
        {
            FileHookArmIncoming(false);   // in-car: no more claims from ambient traffic
        }
        else if (mode == 0)
        {
            // only arm when this is a real out-of-car transition (car was running before),
            // not a flicker inside an already-open loading window
            // Do NOT arm here. Driver-camera mode flickers in chase/external
            // views and would claim a passing car. The overlay arms the claim
            // once on the first chase view; that first non-traffic car is the
            // player's. (Car swaps are handled by the persisted last-car.)
            SLog("scanner: loading (camera invalid/absent) t=%lu\n", (unsigned long)GetTickCount());
        }
    }
    s_camInCar.store(inCar);

    // Editability: the camera is live and we have a confirmed car id (from
    // the driver seat anchor or the chase camera's car-id binding).
    bool editable = inCar && s_car[0] && strcmp(s_car, "?") != 0 &&
                    strcmp(s_car, "(unknown)") != 0;
    s_camEditable.store(editable);
}

static DWORD WINAPI ScanWorker(LPVOID)
{
    ProxyDiag("scanner: worker thread entered");
    DWORD lastCheck = 0;
    while (!s_disabled)
    {
        {
            // Shader-burst detection DISABLED: it grabs other players'
            // streaming cars instead of the local player's car. The chase
            // camera config object (overlay.cpp, +0x290) carries the
            // authoritative player-car id; shader burst is not used.
            char tok[96] = {0};
            FileHookLastNonTrafficCar(tok, sizeof(tok));  // consume token, discard
        }

        // Car identity is event-driven from the two authoritative sources and
        // never guessed here:
        //   - driver views: the seat anchor carried by the composing interior
        //     camera (SetCameraObject -> ScannerSetCarFromAnchor);
        //   - chase views: the active chase camera's own car-id binding
        //     (overlay.cpp ReadChaseCameraCar -> ScannerSetCarFromToken).
        // The old camera-graph BFS scanned arbitrary reachable heap nodes for
        // any known car-id string. After a car swap the graph fans out into
        // world/streaming structures, so the first match was a random car
        // (traffic, other players, garage), overwriting the correct identity
        // every 200 ms - even after its own seat-anchor cross-check had
        // rejected it. Removed: it is not a camera->vehicle binding and only
        // produced wrong cars and wasted CPU.

        if (s_camLocked)
        {
            // The chase-camera car id (overlay.cpp) is now the authoritative
            // source; the pointer-based mem-car heuristic was unreliable and
            // is disabled so it cannot overwrite the correct car.

            DWORD now = GetTickCount();

            if (now - lastCheck >= 40)
            {
                lastCheck = now;
                RefreshCarIdentity();
            }
            UpdateCamState();
        }
        else
        {
            s_camEditable.store(false);
            // When the overlay is hidden, pause longer between loops so
            // the thread does not wake 50×/s doing nothing.
            Sleep(g_overlayOn ? 40 : 250);
            continue;
        }

        // When the overlay is visible, keep the base loop responsive;
        // when hidden, stretch the interval to reduce CPU wakeups.
        Sleep(g_overlayOn ? 40 : 250);
    }
    return 0;
}

// ============================================================================
// In-process heap scanner: finds pointers to the current car's id string.
// Memory diffing proved that ~3 pointer fields change exactly on car swap
// (e.g. CAD_CTSVSedan_16 -> CAD_ATSV_16). These pointers are stable within a
// session, so we scan once at startup and read them each frame. No file
// timing, no camera, no shader burst - just the game's own memory.
// ============================================================================

// Fault-safe memory readers: IsBadReadPtr avoids crashes on freed/reused
// heap pages without requiring SEH (unsupported by MinGW g++ in C++ mode).
static bool MemReadQword(void* addr, uintptr_t& out)
{
    if (IsBadReadPtr(addr, 8)) return false;
    memcpy(&out, addr, 8);
    return true;
}
static bool MemReadBytes(void* addr, void* buf, size_t n)
{
    if (IsBadReadPtr(addr, n)) return false;
    memcpy(buf, addr, n);
    return true;
}
static bool MemIsCommittedReadable(void* addr)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(addr, &mbi, sizeof(mbi))) return false;
    return mbi.State == MEM_COMMIT &&
           (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                           PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
           !(mbi.Protect & PAGE_GUARD);
}

// Check if a null-terminated string at `addr` matches a known car-id pattern.
static const char* MemCheckCarId(void* addr)
{
    if (!MemIsCommittedReadable(addr)) return nullptr;
    char buf[32] = {0};
    if (!MemReadBytes(addr, buf, 31)) return nullptr;
    size_t n = strlen(buf);
    if (n < 8 || n > 30) return nullptr;
    size_t u1 = std::string::npos, u2 = std::string::npos;
    for (size_t i = 0; i < n; i++)
        if (buf[i] == '_') { if (u1 == std::string::npos) u1 = i; u2 = i; }
    if (u1 < 2 || u1 > 4 || u2 == u1 || n - u2 != 3) return nullptr;
    if (!isdigit((unsigned char)buf[u2 + 1]) || !isdigit((unsigned char)buf[u2 + 2])) return nullptr;
    for (size_t a = 0; a < kSeatAnchorCount; a++)
        if (_stricmp(kSeatAnchors[a].name, buf) == 0) return kSeatAnchors[a].name;
    return nullptr;
}

// Scan ~4MB of committed private memory per call for qwords whose dereferenced
// value is a known car-id string. Runs incrementally so it never blocks.
static void MemScanStep()
{
    const size_t kChunk = 4u << 20;   // 4MB per step
    size_t done = 0;
    // Diagnostics: log entry + address every ~2s so we can see if it advances.
    {
        static DWORD s_lastDiag = 0;
        DWORD now = GetTickCount();
        if (now - s_lastDiag >= 2000)
        {
            s_lastDiag = now;
            SLog("scanner: MemScanStep addr=0x%llx active=%d cands=%zu\n",
                 s_memScanAddr, s_memScanActive ? 1 : 0, s_memPtrCands.size());
        }
    }
    while (done < kChunk && s_memScanActive)
    {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)s_memScanAddr, &mbi, sizeof(mbi))) { s_memScanComplete = true; s_memScanActive = false; break; }
        uintptr_t rEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        s_memScanAddr = rEnd;
        // The game's heap (where car pointers live) is around 0x1f00-0x2000.
        // Stop just past it - no need to traverse the rest of user space.
        if (s_memScanAddr >= 0x250000000000ULL)
        {
            s_memScanComplete = true; s_memScanActive = false;
            // Seed the baseline from the shader-burst/confirmed car so the
            // "from current car" transition test has the right starting point.
            if (s_car[0]) s_memCar = s_car;
            SLog("scanner: mem scan COMPLETE (%zu ptrs, seed=%s)\n", s_memPtrCands.size(), s_memCar.c_str());
            break;
        }
        // Log progress by address (every ~4TB) so we can see it advance.
        {
            static uintptr_t s_lastProg = 0;
            if (s_memScanAddr - s_lastProg >= 0x40000000000ULL)
            {
                s_lastProg = s_memScanAddr;
                SLog("scanner: mem scan addr 0x%llx (%zu ptrs)\n", s_memScanAddr, s_memPtrCands.size());
            }
        }
        // Car-pointer regions can be MEM_PRIVATE or MEM_MAPPED. Scan both.
        if (!(mbi.State == MEM_COMMIT &&
              (mbi.Type == MEM_PRIVATE || mbi.Type == MEM_MAPPED) &&
              (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                              PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) &&
              !(mbi.Protect & PAGE_GUARD))) continue;
        uintptr_t p = (uintptr_t)mbi.BaseAddress;
        while (p + 8 <= rEnd && done < kChunk)
        {
            uintptr_t q = 0;
            if (!MemReadQword((void*)p, q)) { p += 8; done += 8; continue; }
            if (q > 0x10000 && q < 0x1000000000000ULL)
            {
                if (const char* car = MemCheckCarId((void*)q))
                    s_memPtrCands.insert(p);
            }
            p += 8; done += 8;
            s_memScanTotal += 8;
            if ((s_memScanTotal / (1u << 30)) != ((s_memScanTotal - 8) / (1u << 30)))
                SLog("scanner: mem scan at 0x%llx (%zu ptrs)\n", s_memScanAddr, s_memPtrCands.size());
        }
    }
}

// A real car swap is uniquely identified by pointers that change FROM the
// current car TO a new car (the proven diff showed exactly 3 doing this).
// Streaming-car churn changes random cars and never matches this pattern.
static void MemUpdateCar()
{
    // Require a meaningful candidate set before trusting transitions.
    if (s_memPtrCands.size() < 200) return;

    // Count transitions FROM the current car to each new car.
    std::map<std::string, int> transitions;
    if (s_memCar.empty() && s_car[0]) s_memCar = s_car;  // seed baseline
    std::string curCar = s_memCar;
    for (uintptr_t p : s_memPtrCands)
    {
        uintptr_t q = 0;
        if (!MemReadQword((void*)p, q)) continue;
        if (q <= 0x10000 || q >= 0x1000000000000ULL) continue;
        const char* car = MemCheckCarId((void*)q);
        if (!car) continue;
        std::string carStr(car);
        auto it = s_memPtrLastTarget.find(p);
        if (it != s_memPtrLastTarget.end() && it->second != carStr)
        {
            // Only count a change away from the current car - that's a swap.
            if (_stricmp(it->second.c_str(), curCar.c_str()) == 0)
                transitions[carStr]++;
        }
        s_memPtrLastTarget[p] = carStr;  // update last known target
    }

    std::string best; int bc = 0;
    for (auto& [c, n] : transitions) if (n > bc) { bc = n; best = c; }
    if (bc >= 2 && !best.empty() && best != s_memCar)
    {
        s_memCar = best;
        SLog("scanner: mem-car swap -> %s (%d ptrs from %s)\n", best.c_str(), bc, curCar.c_str());
    }
}

// ---------------------------------------------------------------------------
// Writable-folder helpers (shared with the overlay)
// ---------------------------------------------------------------------------
bool ScannerFolderWritable(const char* folder)
{
    char probe[MAX_PATH];
    snprintf(probe, sizeof(probe), "%s\\.fh6_write_test", folder);
    FILE* f = fopen(probe, "wb");
    if (!f) return false;
    fputc('x', f);
    fclose(f);
    if (GetFileAttributesA(probe) == INVALID_FILE_ATTRIBUTES) return false;
    DeleteFileA(probe);
    return true;
}

// Tool data directory, cached after first resolution:
//   - the game folder (where the DLL lives) when it is writable - the normal
//     case and the historic behaviour, keeping every file next to the game;
//   - otherwise %LOCALAPPDATA%\FH6CamTool (created on demand) so the per-car
//     memory, the learned anchors and the log still persist on locked-down
//     installs where the game folder is read-only.
// The loose-override XML tree is NOT covered: it must live in the game folder
// because that is where the game reads it.
static std::string s_dataDirCache;
std::string ScannerDataDir(bool create)
{
    if (!s_dataDirCache.empty()) return s_dataDirCache;

    HMODULE self = nullptr;
    char root[MAX_PATH] = {0};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)&ScannerDataDir, &self) &&
        ModuleDirShortA(self, root, sizeof(root)))
    {
        if (ScannerFolderWritable(root)) { s_dataDirCache = root; return s_dataDirCache; }
    }

    // Wide environment read + short path, for the same non-ASCII reason.
    wchar_t wlad[MAX_PATH] = {0};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", wlad, MAX_PATH);
    if (n && n < MAX_PATH)
    {
        wchar_t wshort[MAX_PATH] = {0};
        DWORD m = GetShortPathNameW(wlad, wshort, MAX_PATH);
        const wchar_t* use = (m && m < MAX_PATH) ? wshort : wlad;
        char lad[MAX_PATH] = {0};
        if (WideCharToMultiByte(CP_ACP, 0, use, -1, lad, sizeof(lad), nullptr, nullptr) > 0)
        {
            char p[MAX_PATH];
            snprintf(p, sizeof(p), "%s\\FH6CamTool", lad);
            if (create) CreateDirectoryA(p, nullptr);   // best effort; probed below
            if (ScannerFolderWritable(p)) { s_dataDirCache = p; return s_dataDirCache; }
        }
    }
    return std::string();   // nowhere writable - callers degrade (log silent, memory session-only)
}

// ---------------------------------------------------------------------------
// Per-car data files live inside the car's own folder under mediapc\Cars:
//   <data dir>\mediapc\Cars\<Car>\fh6camtool_car.txt
//   <data dir>\mediapc\Cars\<Car>\fh6camtool_bake.txt
//   <data dir>\mediapc\Cars\<Car>\fh6camtool_chase.txt
// Nothing car-specific is written to the game's main folder any more.
// ---------------------------------------------------------------------------
static std::string LowerAsciiCar(const std::string& s)
{
    std::string r = s;
    for (size_t i = 0; i < r.size(); i++)
        if (r[i] >= 'A' && r[i] <= 'Z') r[i] = (char)(r[i] - 'A' + 'a');
    return r;
}

std::string ScannerCarDataPath(const char* car, const char* fileName)
{
    if (!car || !car[0] || !fileName || !fileName[0]) return std::string();
    if (strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0) return std::string();
    std::string dir = ScannerDataDir(true);
    if (dir.empty()) return std::string();
    const char* canon = CanonicalAnchorName(car);
    char folder[80];
    size_t n = 0;
    for (const char* p = canon; p && *p && n + 1 < sizeof(folder); ++p)
    {
        const char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-')
            folder[n++] = c;
        else
            return std::string();
    }
    if (n == 0) return std::string();
    folder[n] = 0;
    std::string base = dir + "\\mediapc";
    CreateDirectoryA(base.c_str(), nullptr);
    base += "\\Cars";
    CreateDirectoryA(base.c_str(), nullptr);
    std::string carDir = base + "\\" + folder;
    CreateDirectoryA(carDir.c_str(), nullptr);
    return carDir + "\\" + fileName;
}

// Recover the lowercase car token from a per-car data file path. Handles both
// the new mediapc\Cars\<Car>\<generic name> layout and a legacy root file
// named "<legacyPrefix><car>.txt".
std::string ScannerCarFromCarFilePath(const std::string& path, const char* legacyPrefix)
{
    const size_t slash = path.find_last_of("\\/");
    const std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    const size_t plen = legacyPrefix ? strlen(legacyPrefix) : 0;
    if (plen && name.compare(0, plen, legacyPrefix) == 0)
    {
        std::string car = name.substr(plen);
        const size_t dot = car.rfind(".txt");
        if (dot != std::string::npos) car = car.substr(0, dot);
        return LowerAsciiCar(car);
    }
    if (slash == std::string::npos) return std::string();
    const size_t prev = path.find_last_of("\\/", slash - 1);
    const size_t start = (prev == std::string::npos) ? 0 : prev + 1;
    return LowerAsciiCar(path.substr(start, slash - start));
}

// Move legacy game-root files "<legacyPrefix><car>.txt" into each car's own
// mediapc\Cars\<Car>\ folder as <newName>. Safe to call repeatedly.
void ScannerMigrateLegacyCarFiles(const char* legacyPrefix, const char* newName)
{
    if (!legacyPrefix || !legacyPrefix[0] || !newName || !newName[0]) return;
    std::string dir = ScannerDataDir(true);
    if (dir.empty()) return;
    std::string glob = dir + "\\" + legacyPrefix + "*.txt";
    WIN32_FIND_DATAA fd{};
    HANDLE h = FindFirstFileA(glob.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    const size_t plen = strlen(legacyPrefix);
    do
    {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string name = fd.cFileName;
        const size_t dot = name.rfind(".txt");
        if (dot == std::string::npos || dot <= plen) continue;
        const std::string car = name.substr(plen, dot - plen);
        if (car.empty()) continue;
        const std::string target = ScannerCarDataPath(car.c_str(), newName);
        if (target.empty()) continue;
        const std::string src = dir + "\\" + name;
        if (GetFileAttributesA(target.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            if (!MoveFileExA(src.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING))
                SLog("scanner: could not migrate %s -> %s (err=%lu)\n",
                     src.c_str(), target.c_str(), GetLastError());
        }
        else
        {
            // A newer per-car file already exists: drop the stale root copy.
            DeleteFileA(src.c_str());
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
bool ScannerInit(FILE* log)
{
    s_log = log;
    LoadLearnedAnchors();
    BuildSeatXMap();
    BuildExtraAnchors();
    BuildExtraAnchorFull();
    ScannerEnsureMediappcCarsDir();   // create <module>\mediapc\Cars if missing
    ScannerMigrateLegacyCarFiles("fh6camtool_car_", "fh6camtool_car.txt");
    ScannerMigrateLegacyCarFiles("fh6camtool_bake_", "fh6camtool_bake.txt");
    ScannerMigrateLegacyCarFiles("fh6camtool_chase_", "fh6camtool_chase.txt");
    return true;
}

void ScannerShutdown()
{
    s_disabled = true;
    s_camObj.store(nullptr);
    s_camLocked = false;
    s_camEditable = false;
}

void ScannerLateInit()
{
    CreateThread(nullptr, 0, ScanWorker, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, DriverHoldThread, nullptr, 0, nullptr);
}

// ---------------------------------------------------------------------------
// Public settings API - one entry per (car, camera mode)
// ---------------------------------------------------------------------------
static void EnsureSetLock()
{
    // s_setLock is an SRWLOCK_INIT static: no runtime init required.
}

bool ScannerSettingsGet(const char* car, const char* mode, float* x, float* y, float* z, float* tilt)
{
    EnsureSetLock();
    const std::string key = SettingsKey(car, mode);
    AcquireSRWLockExclusive(&s_setLock);
    auto it = s_settings.find(key);
    const bool found = (it != s_settings.end());
    if (found)
    {
        if (x)    *x    = it->second.x;
        if (y)    *y    = it->second.y;
        if (z)    *z    = it->second.z;
        if (tilt) *tilt = it->second.tilt;
    }
    else
    {
        if (x)    *x    = 0.0f;
        if (y)    *y    = 0.0f;
        if (z)    *z    = 0.0f;
        if (tilt) *tilt = 0.0f;
    }
    ReleaseSRWLockExclusive(&s_setLock);
    return found;
}

void ScannerNoteBoundCarId(const char* token)
{
    if (!token || !token[0]) return;
    if (s_bindCar[0] && _stricmp(s_bindCar, token) == 0 &&
        s_carCertain.load(std::memory_order_relaxed))
        return;
    ScannerSetCarFromToken(token);
}

void ScannerSetCarFromToken(const char* token)
{
    if (!token || !token[0]) return;
    const char* pretty = CanonicalAnchorName(token);   // DLC car -> token itself
    const char* carName = PrettyForCar(pretty);
    // Remember the authoritative car id the chase camera bound even if the
    // displayed name already matches: the driver-camera path uses it to
    // corroborate a seat-anchor tie-break and learn the live eye anchor.
    strcpy_s(s_bindCar, sizeof(s_bindCar), pretty);
    bool changed = false;
    AcquireSRWLockExclusive(&s_carLock);
    if (strcmp(s_car, carName) != 0)
    {
        SLog("scanner: player car at load -> %s\n", carName);
        strcpy_s(s_car, sizeof(s_car), carName);
        s_carCertain.store(true);
        s_carGen.fetch_add(1, std::memory_order_release);
        changed = true;
    }
    else if (!s_carCertain.load())
    {
        s_carCertain.store(true);
    }
    ReleaseSRWLockExclusive(&s_carLock);
    if (changed) SaveLastCar(carName);
}

// Solid, view-independent car detection: resolve the seat anchor carried by
// the local player's driver camera object (which exists in memory in every
// view, including chase). The anchor table is universal (built into the tool)
// and needs no compose timing, file loads or camera cycling.
void ScannerSetCarFromAnchor(uint32_t bits, float anchorY, float anchorZ)
{
    // In a chase view the chase camera's own car-id string (camera+0x290) is
    // the game's camera->vehicle binding and is authoritative; a stale or
    // cached driver-camera anchor must never fight it.
    if (ScannerCameraCarActive()) return;
    bool certain = false;
    const char* matched = ResolveCar(bits, anchorY, anchorZ, &certain);
    if (!matched || !certain) return;
    const char* carName = PrettyForCar(matched);
    if (strcmp(s_car, carName) == 0)
    {
        s_carCertain.store(true);
        return;
    }
    if (!(anchorY > -0.6f && anchorY < 2.5f && fabsf(anchorZ) > 1e-6f && anchorZ > -1.6f && anchorZ < 1.6f))
        return;
    SLog("scanner: player car (anchor scan) -> %s\n", carName);
    AcquireSRWLockExclusive(&s_carLock);
    strcpy_s(s_car, sizeof(s_car), carName);
    strcpy_s(s_bindCar, sizeof(s_bindCar), matched);
    s_carCertain.store(true);
    s_carGen.fetch_add(1, std::memory_order_release);
    ReleaseSRWLockExclusive(&s_carLock);
    SaveLastCar(carName);
}

bool ScannerSnapshotCarMode(char* car, size_t carCap, char* mode, size_t modeCap,
                            uint32_t* carGen, uint32_t* modeGen)
{
    if (!car || !carCap || !mode || !modeCap) return false;
    car[0] = 0; mode[0] = 0;
    AcquireSRWLockShared(&s_carLock);
    const uint32_t cg = s_carGen.load(std::memory_order_acquire);
    strncpy_s(car, carCap, s_car, _TRUNCATE);
    ReleaseSRWLockShared(&s_carLock);
    AcquireSRWLockExclusive(&s_modeLock);
    const uint32_t mg = s_modeGen.load(std::memory_order_acquire);
    strncpy_s(mode, modeCap, s_activeMode, _TRUNCATE);
    ReleaseSRWLockExclusive(&s_modeLock);
    if (carGen) *carGen = cg;
    if (modeGen) *modeGen = mg;
    return true;
}

void ScannerSettingsSet(const char* car, const char* mode, float x, float y, float z, float tilt)
{
    if (!car || !car[0]) return;
    EnsureSetLock();
    const std::string key = SettingsKey(car, mode);
    AcquireSRWLockExclusive(&s_setLock);
    auto it = s_settings.find(key);
    const bool nonzero = (x != 0.0f || y != 0.0f || z != 0.0f || tilt != 0.0f);
    // A non-zero live edit is also the new saved state. A temporary all-zero
    // state (ZERO button, stock camera) must NEVER overwrite the saved state,
    // otherwise LOAD cannot restore the user's offsets after pressing ZERO.
    if (it != s_settings.end() &&
        it->second.x == x && it->second.y == y &&
        it->second.z == z && it->second.tilt == tilt &&
        (!nonzero || (it->second.savedValid &&
                      it->second.sx == x && it->second.sy == y &&
                      it->second.sz == z && it->second.st == tilt)))
    {
        ReleaseSRWLockExclusive(&s_setLock);
        return;
    }
    ModeSettings& e = s_settings[key];
    e.x = x; e.y = y; e.z = z; e.tilt = tilt;
    if (nonzero)
    {
        e.sx = x; e.sy = y; e.sz = z; e.st = tilt;
        e.savedValid = true;
    }
    s_settingsGen.fetch_add(1, std::memory_order_release);
    ReleaseSRWLockExclusive(&s_setLock);
}

bool ScannerSettingsSavedGet(const char* car, const char* mode, float* x, float* y, float* z, float* tilt)
{
    if (!car || !car[0]) return false;
    EnsureSetLock();
    const std::string key = SettingsKey(car, mode);
    AcquireSRWLockExclusive(&s_setLock);
    auto it = s_settings.find(key);
    bool found = false;
    float vx = 0, vy = 0, vz = 0, vt = 0;
    if (it != s_settings.end())
    {
        if (it->second.savedValid)
        {
            vx = it->second.sx; vy = it->second.sy; vz = it->second.sz; vt = it->second.st;
            found = true;
        }
        else if (it->second.x != 0.0f || it->second.y != 0.0f ||
                 it->second.z != 0.0f || it->second.tilt != 0.0f)
        {
            // Safety net for entries created without going through the setter
            // (or loaded from a file without the saved columns).
            vx = it->second.x; vy = it->second.y; vz = it->second.z; vt = it->second.tilt;
            found = true;
        }
    }
    ReleaseSRWLockExclusive(&s_setLock);
    if (found)
    {
        if (x) *x = vx;
        if (y) *y = vy;
        if (z) *z = vz;
        if (tilt) *tilt = vt;
    }
    return found;
}

void ScannerSettingsForget(const char* car, const char* mode)
{
    if (!car || !car[0]) return;
    EnsureSetLock();
    const std::string key = SettingsKey(car, mode);
    AcquireSRWLockExclusive(&s_setLock);
    if (s_settings.erase(key) > 0)
        s_settingsGen.fetch_add(1, std::memory_order_release);
    ReleaseSRWLockExclusive(&s_setLock);
}

void ScannerSettingsForgetCar(const char* car)
{
    if (!car || !car[0]) return;
    EnsureSetLock();
    std::string lc;
    for (size_t i = 0; car[i]; i++)
        lc += (car[i] >= 'A' && car[i] <= 'Z') ? (char)(car[i] + 32) : car[i];
    const std::string prefix = lc + "\t";
    AcquireSRWLockExclusive(&s_setLock);
    bool erased = false;
    for (auto it = s_settings.begin(); it != s_settings.end(); )
        if (it->first.compare(0, prefix.size(), prefix) == 0) { it = s_settings.erase(it); erased = true; }
        else ++it;
    if (erased) s_settingsGen.fetch_add(1, std::memory_order_release);
    ReleaseSRWLockExclusive(&s_setLock);
}

void ScannerSettingsBakedSet(const char* car, const char* mode, float bx, float by, float bz, float bt)
{
    if (!car || !car[0]) return;
    EnsureSetLock();
    const std::string key = SettingsKey(car, mode);
    AcquireSRWLockExclusive(&s_setLock);
    auto it = s_settings.find(key);
    if (it != s_settings.end() && it->second.bx == bx && it->second.by == by &&
        it->second.bz == bz && it->second.bt == bt && it->second.btValid)
    {
        ReleaseSRWLockExclusive(&s_setLock);
        return;
    }
    ModeSettings& e = s_settings[key];
    e.bx = bx; e.by = by; e.bz = bz; e.bt = bt; e.btValid = true;
    s_settingsGen.fetch_add(1, std::memory_order_release);
    ReleaseSRWLockExclusive(&s_setLock);
    // Nothing else to do: the subtraction uses s_loadedBake (what the game
    // actually has), so rewriting the marker cannot move the camera.
}

// Update only the positional half of a bake record (XML re-sync), leaving the
// baked tilt exactly as the last APPLY recorded it.
void ScannerSettingsBakedUpdatePos(const char* car, const char* mode, float bx, float by, float bz)
{
    if (!car || !car[0]) return;
    EnsureSetLock();
    const std::string key = SettingsKey(car, mode);
    AcquireSRWLockExclusive(&s_setLock);
    auto it = s_settings.find(key);
    if (it != s_settings.end() && it->second.bx == bx && it->second.by == by && it->second.bz == bz)
    {
        ReleaseSRWLockExclusive(&s_setLock);
        return;
    }
    ModeSettings& e = s_settings[key];
    e.bx = bx; e.by = by; e.bz = bz;
    s_settingsGen.fetch_add(1, std::memory_order_release);
    ReleaseSRWLockExclusive(&s_setLock);
    // See above: the camera follows s_loadedBake, not this marker.
}

bool ScannerSettingsBakedGet(const char* car, const char* mode, float* bx, float* by, float* bz,
                             float* bt, bool* btValid)
{
    EnsureSetLock();
    const std::string key = SettingsKey(car, mode);
    AcquireSRWLockExclusive(&s_setLock);
    auto it = s_settings.find(key);
    const bool found = (it != s_settings.end());
    if (bx) *bx = found ? it->second.bx : 0.0f;
    if (by) *by = found ? it->second.by : 0.0f;
    if (bz) *bz = found ? it->second.bz : 0.0f;
    if (bt) *bt = (found && it->second.btValid) ? it->second.bt : 0.0f;
    if (btValid) *btValid = (found && it->second.btValid);
    ReleaseSRWLockExclusive(&s_setLock);
    return found;
}

// -- persistence ------------------------------------------------------------
// Driver-camera edits live in ONE FILE PER CAR, named by the car id (the same
// car name the footer shows), so a car's saved views can be inspected or
// deleted as a unit - deleting the file returns that car to stock:
//   <data dir>\fh6camtool_car_<car>.txt
//     <car>\t<camera mode>\t<x> <y> <z> <tilt>\t<baked x> <baked y> <baked z> [baked tilt]
// The older single-camera layout (<car>\t<x> <y> <z> <tilt>) is still read:
// it is the cockpit camera. The legacy monolith fh6camtool_offsets.txt is
// read once for migration and removed after the per-car files are written.
static std::string SettingsFilePath()
{
    std::string dir = ScannerDataDir(true);
    if (dir.empty()) return std::string();
    return dir + "\\fh6camtool_offsets.txt";   // legacy monolith (migration source)
}
static std::string CarSettingsPath(const std::string& carLower)
{
    return ScannerCarDataPath(carLower.c_str(), "fh6camtool_car.txt");
}
static std::string LowerAsciiStr(const std::string& s)
{
    std::string r = s;
    for (size_t i = 0; i < r.size(); i++)
        if (r[i] >= 'A' && r[i] <= 'Z') r[i] = (char)(r[i] - 'A' + 'a');
    return r;
}
static bool ReadWholeFileBytes(const std::string& path, std::string& out)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}
static bool WriteWholeFileBytes(const std::string& path, const std::string& data)
{
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}
// Every per-car settings file: mediapc\Cars\<Car>\fh6camtool_car.txt, plus
// any legacy root file that could not be migrated (sorted for stable order).
static std::vector<std::string> ListCarSettingsFiles(const std::string& dir)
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
            const std::string p = carsDir + "\\" + fd.cFileName + "\\fh6camtool_car.txt";
            if (GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES) out.push_back(p);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    // Legacy root leftovers (normally migrated at startup; keep loading them
    // if a move failed so no data is lost).
    h = FindFirstFileA((dir + "\\fh6camtool_car_*.txt").c_str(), &fd);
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

// -- last confirmed car (universal chase-view footer) -----------------------
// In a chase view no driver camera composes, so the seat-anchor path never
// identifies the car. Persist the last car the tool DID confirm (any view),
// so the footer can still show the car's file name in chase.
static std::string LastCarFilePath()
{
    std::string dir = ScannerDataDir(true);
    if (dir.empty()) return std::string();
    std::string base = dir + "\\mediapc";
    CreateDirectoryA(base.c_str(), nullptr);
    base += "\\Cars";
    CreateDirectoryA(base.c_str(), nullptr);
    const std::string p = base + "\\fh6camtool_lastcar.txt";
    const std::string legacy = dir + "\\fh6camtool_lastcar.txt";
    if (GetFileAttributesA(p.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesA(legacy.c_str()) != INVALID_FILE_ATTRIBUTES)
        MoveFileExA(legacy.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING);
    return p;
}
static void SaveLastCar(const char* car)
{
    if (!car || !car[0] || strcmp(car, "?") == 0 || strcmp(car, "(unknown)") == 0) return;
    std::string path = LastCarFilePath();
    if (path.empty()) return;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "%s\n", car);
    fclose(f);
    strncpy_s(s_lastCar, sizeof(s_lastCar), car, _TRUNCATE);
}
static void LoadLastCar()
{
    std::string path = LastCarFilePath();
    if (path.empty()) return;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return;
    char buf[96] = {0};
    if (fgets(buf, sizeof(buf), f))
    {
        size_t n = strlen(buf);
        while (n && (buf[n-1] == '\n' || buf[n-1] == '\r')) buf[--n] = 0;
        if (n) strncpy_s(s_lastCar, sizeof(s_lastCar), buf, _TRUNCATE);
    }
    fclose(f);
}
const char* ScannerLastCar() { return s_lastCar; }

// Parse one settings file (legacy monolith or a per-car file) into the map.
// Later files override earlier ones for the same (car, mode) key.
static int LoadSettingsFileIntoMap(const std::string& path, int& logged)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return 0;
    int count = 0;
    char line[512];
    AcquireSRWLockExclusive(&s_setLock);
    while (fgets(line, sizeof(line), f))
    {
        // split on tabs: car \t mode \t live x y z tilt \t baked x y z tilt \t saved x y z tilt
        char* fields[5] = { nullptr, nullptr, nullptr, nullptr, nullptr };
        int nf = 0;
        char* p = line;
        while (nf < 5)
        {
            fields[nf++] = p;
            char* t = strchr(p, '\t');
            if (!t) break;
            *t = 0;
            p = t + 1;
        }
        if (nf < 2) continue;
        if (!fields[0][0] || fields[0][0] == '#') continue;

        char mode[32] = "Dash";
        const char* nums = nullptr;
        const char* bakedNums = nullptr;
        const char* savedNums = nullptr;
        if (nf >= 3) {
            strncpy_s(mode, sizeof(mode), fields[1], _TRUNCATE);
            nums = fields[2];
            if (nf >= 4) bakedNums = fields[3];
            if (nf >= 5) savedNums = fields[4];
        }
        else { nums = fields[1]; }

        float x = 0, y = 0, z = 0, t = 0;
        if (sscanf_s(nums, "%f %f %f %f", &x, &y, &z, &t) != 4) continue;
        float bx = 0, by = 0, bz = 0, bt = 0;
        bool btValid = false;
        if (bakedNums) {
            int n = sscanf_s(bakedNums, "%f %f %f %f", &bx, &by, &bz, &bt);
            // An all-zero baked half means "never APPLY-baked", even if the
            // row carries four numbers (older saves always wrote them). Treat
            // it as invalid so LOAD does not restore zeros as a "bake".
            if (n >= 4 && (bx != 0.0f || by != 0.0f || bz != 0.0f || bt != 0.0f))
                btValid = true;
            else
                bx = by = bz = bt = 0.0f;
        }

        float sx = x, sy = y, sz = z, st = t;
        bool savedValid = (x != 0.0f || y != 0.0f || z != 0.0f || t != 0.0f);
        if (savedNums) {
            float fx = 0, fy = 0, fz = 0, ft = 0;
            if (sscanf_s(savedNums, "%f %f %f %f", &fx, &fy, &fz, &ft) == 4)
            {
                sx = fx; sy = fy; sz = fz; st = ft;
                savedValid = (fx != 0.0f || fy != 0.0f || fz != 0.0f || ft != 0.0f);
            }
        }

        const std::string key = SettingsKey(fields[0], mode);
        ModeSettings& e = s_settings[key];
        e.x = x; e.y = y; e.z = z; e.tilt = t;
        e.bx = bx; e.by = by; e.bz = bz; e.bt = bt; e.btValid = btValid;
        e.sx = sx; e.sy = sy; e.sz = sz; e.st = st; e.savedValid = savedValid;
        count++;
        if (x || y || z || t)
        {
            if (logged < 12) {
                logged++;
                SLog("scanner:   resumed %s\t%s = %.4f %.4f %.4f tilt %.3f\n", fields[0], mode, (double)x, (double)y, (double)z, (double)t);
            }
        }
    }
    ReleaseSRWLockExclusive(&s_setLock);
    fclose(f);
    return count;
}

void ScannerSettingsLoad()
{
    EnsureSetLock();
    const std::string dir = ScannerDataDir(true);
    if (dir.empty()) { SLog("scanner: settings dir EMPTY - no resume possible\n"); return; }

    int logged = 0;
    int filesRead = 0;

    // 1) legacy monolith first (migration source), then the per-car files
    //    override it key by key. After the first save the monolith is gone.
    const std::string legacy = SettingsFilePath();
    if (!legacy.empty() && GetFileAttributesA(legacy.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        SLog("scanner: loading legacy settings from %s\n", legacy.c_str());
        LoadSettingsFileIntoMap(legacy, logged);
        filesRead++;
    }

    // 2) one file per car: fh6camtool_car_<car>.txt
    const std::vector<std::string> carFiles = ListCarSettingsFiles(dir);
    for (size_t i = 0; i < carFiles.size(); i++)
    {
        LoadSettingsFileIntoMap(carFiles[i], logged);
        filesRead++;
    }
    if (filesRead == 0)
        SLog("scanner: no settings files found in %s\n", dir.c_str());

    LoadLastCar();
    AcquireSRWLockExclusive(&s_setLock);
    const int total = (int)s_settings.size();
    ReleaseSRWLockExclusive(&s_setLock);
    SLog("scanner: loaded %d per-car/per-camera settings from %d file(s) (last car: %s)\n", total, filesRead,
         s_lastCar[0] ? s_lastCar : "-");
}

void ScannerSettingsSave()
{
    EnsureSetLock();
    const unsigned long long saveGen = s_settingsGen.load(std::memory_order_acquire);
    if (saveGen == s_settingsSavedGen.load(std::memory_order_acquire)) return;
    const std::string dir = ScannerDataDir(true);
    if (dir.empty()) return;

    // Snapshot the map grouped by car (key is "<lowercase car>\t<mode>").
    std::map<std::string, std::string> byCar;
    AcquireSRWLockExclusive(&s_setLock);
    for (std::map<std::string, ModeSettings>::const_iterator it = s_settings.begin();
         it != s_settings.end(); ++it)
    {
        // Stock rows (everything zero, baked half included) are not saved:
        // a car with no edits has no file at all, exactly like the per-car
        // chase files. Deleting a car's file then sticks - it is not
        // recreated from zero rows on the next save.
        const ModeSettings& ms = it->second;
        if (ms.x == 0.0f && ms.y == 0.0f && ms.z == 0.0f && ms.tilt == 0.0f &&
            ms.bx == 0.0f && ms.by == 0.0f && ms.bz == 0.0f && ms.bt == 0.0f &&
            !ms.savedValid &&
            ms.sx == 0.0f && ms.sy == 0.0f && ms.sz == 0.0f && ms.st == 0.0f)
            continue;
        size_t tab = it->first.find('\t');
        std::string car = (tab == std::string::npos) ? it->first : it->first.substr(0, tab);
        std::string mode = (tab == std::string::npos) ? std::string("Dash") : it->first.substr(tab + 1);
        // Traffic variants are AI cars: never persist offsets under them
        // (identity flapping in older builds polluted a traffic car's file
        // with the player's values). Skipping them here also lets the
        // orphan cleanup below delete any such stale file.
        if (car.find("traffic") != std::string::npos) continue;
        char buf[512];
        snprintf(buf, sizeof(buf), "%s\t%s\t%.4f %.4f %.4f %.4f\t%.6f %.6f %.6f %.6f\t%.4f %.4f %.4f %.4f\n",
                 car.c_str(), mode.c_str(),
                 (double)ms.x, (double)ms.y,
                 (double)ms.z, (double)ms.tilt,
                 (double)ms.bx, (double)ms.by, (double)ms.bz,
                 (double)ms.bt,
                 (double)ms.sx, (double)ms.sy,
                 (double)ms.sz, (double)ms.st);
        byCar[car] += buf;
    }
    ReleaseSRWLockExclusive(&s_setLock);

    // Write one file per car. Saved every interval - do not spam the log,
    // and skip files whose content is unchanged.
    const char* kHeader =
        "# FH6 Cam Tool - per-car, per-camera-mode offsets\n"
        "# <car>\t<camera mode>\t<live x> <y> <z> <tilt>\t<baked x> <baked y> <baked z> <baked tilt>\t<saved x> <y> <z> <tilt>\n";
    bool allOk = true;
    for (std::map<std::string, std::string>::const_iterator it = byCar.begin(); it != byCar.end(); ++it)
    {
        const std::string path = CarSettingsPath(it->first);
        if (path.empty()) { allOk = false; continue; }
        const std::string content = std::string(kHeader) + it->second;
        std::string existing;
        if (ReadWholeFileBytes(path, existing) && existing == content) continue;
        if (!WriteWholeFileBytes(path, content))
        {
            allOk = false;
            SLog("scanner: could not write %s - folder not writable?\n", path.c_str());
        }
    }

    // Cars no longer in the map (RESET / forgotten) lose their file, so a
    // reset car is stock on disk as well as in memory.
    const std::vector<std::string> files = ListCarSettingsFiles(dir);
    for (size_t i = 0; i < files.size(); i++)
    {
        const std::string car = ScannerCarFromCarFilePath(files[i], "fh6camtool_car_");
        if (!car.empty() && byCar.find(car) == byCar.end())
            DeleteFileA(files[i].c_str());
    }

    // Migration complete: every entry now lives in its per-car file.
    if (allOk)
    {
        const std::string legacy = SettingsFilePath();
        if (!legacy.empty() && GetFileAttributesA(legacy.c_str()) != INVALID_FILE_ATTRIBUTES)
            DeleteFileA(legacy.c_str());
        s_settingsSavedGen.store(saveGen, std::memory_order_release);
    }
}

// The folder the game runs from (the exe sits next to media\Cars).
static std::string GameFolderPath()
{
    return ScannerGameDir();
}

// Read a float attribute out of a Locators.xml block.
static bool ReadFloatAttrIn(const std::string& block, const char* attr, float& out)
{
    size_t p = block.find(attr);
    if (p == std::string::npos) return false;
    size_t v = p + strlen(attr);
    size_t e = block.find('"', v);
    if (e == std::string::npos) return false;
    out = (float)atof(block.substr(v, e - v).c_str());
    return true;
}

// Read a locator's translation out of a Locators.xml document.
static bool ReadLocatorFromXml(const std::string& xml, const char* locator, float out[3])
{
    if (!xml.empty() && locator)
    {
        std::string marker = std::string("<Name value=\"") + locator + "\"";
        size_t nm = xml.find(marker);
        if (nm != std::string::npos)
        {
            size_t bStart = xml.rfind("<Locator", nm);
            size_t bEnd = xml.find("</Locator>", nm);
            if (bStart != std::string::npos && bEnd != std::string::npos)
            {
                std::string blk = xml.substr(bStart, bEnd - bStart);
                if (ReadFloatAttrIn(blk, "value._41=\"", out[0]) &&
                    ReadFloatAttrIn(blk, "value._42=\"", out[1]) &&
                    ReadFloatAttrIn(blk, "value._43=\"", out[2]))
                    return true;
            }
        }
    }
    return false;
}

// The position the game SHIPPED a locator at. The seat cameras come from the
// in-memory anchor table; every other locator is read straight out of the
// car's own Locators.xml inside its zip - so the stock data is always the
// game's own, for every camera mode.
bool ScannerStockLocator(const char* car, const char* locator, float out[3])
{
    if (!car || !car[0] || !locator || !out) return false;
    if (_stricmp(locator, "carLocator_seatCamLF") == 0) return ScannerStockLF(car, out);
    if (_stricmp(locator, "carLocator_seatCamRF") == 0) return ScannerStockRF(car, out);

    const std::string dir = GameFolderPath();
    if (dir.empty()) return false;
    char zip[MAX_PATH];
    snprintf(zip, sizeof(zip), "%s\\media\\Cars\\%s.zip", dir.c_str(), car);
    std::string xml;
    char reason[64] = {0};
    if (!ZipExtractToString(zip, "locators.xml", xml, reason, sizeof(reason))) return false;
    return ReadLocatorFromXml(xml, locator, out);
}

// The car locator a camera class reads its position from, straight from the
// game's own camera definition table.
bool ScannerClassLocator(const char* mode, char* out, size_t cap)
{
    if (!mode || !mode[0] || !out || cap == 0) return false;
    out[0] = 0;
    return DiscoverClassLocator(mode, out, cap);
}

// Read a locator's CURRENT position out of the car's override XML.
bool ScannerCurrentLocator(const char* car, const char* locator, float out[3])
{
    if (!car || !car[0] || !locator || !out) return false;
    const std::string dir = GameFolderPath();
    if (dir.empty()) return false;
    char loose[MAX_PATH];
    snprintf(loose, sizeof(loose), "%s\\mediapc\\Cars\\%s\\Locators.xml", dir.c_str(), car);
    FILE* f = fopen(loose, "rb");
    if (!f) return false;
    std::string xml;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) xml.append(buf, n);
    fclose(f);
    return ReadLocatorFromXml(xml, locator, out);
}

bool ScannerStockLF(const char* car, float out[3])
{
    if (!car || !out) return false;
    auto it = s_carNameToLF.find(car);
    if (it == s_carNameToLF.end()) return false;
    out[0] = it->second[0]; out[1] = it->second[1]; out[2] = it->second[2];
    return true;
}

bool ScannerStockRF(const char* car, float out[3])
{
    if (!car || !out) return false;
    auto it = s_carNameToRF.find(car);
    if (it == s_carNameToRF.end()) return false;
    out[0] = it->second[0]; out[1] = it->second[1]; out[2] = it->second[2];
    return true;
}

// Sync the tracked camera base to the position the XML now encodes. The game
// does not always re-read the XML the instant it is rewritten, so the tool
// keeps its own copy of carBase. After any APPLY / LOAD / RESET we make that
// copy agree with the file we just wrote, and the camera stays put instead of
// jumping to a stale position.
void ScannerSetTrackedBase(float bx, float by, float bz)
{
    AcquireSRWLockExclusive(&s_modeLock);
    for (int i = 0; i < s_modeCount; i++)
    {
        ModeState& st = s_modes[i];
        if (st.seen)
        {
            st.base[0] = bx;
            st.base[1] = by;
            st.base[2] = bz;
            st.written[0] = bx;
            st.written[1] = by;
            st.written[2] = bz;
            st.written[3] = st.base[3];
        }
    }
    ReleaseSRWLockExclusive(&s_modeLock);
}

bool ScannerInCar() { return s_camInCar.load(); }
uint32_t ScannerLastComposeTick() { return s_lastHookTick.load(std::memory_order_relaxed); }

// --- car motion detection ---------------------------------------------------
// The garage menu and a chase view produce exactly the same signal (no driver
// camera composes), so chase auto-detection needs one more bit of information
// we actually have: the cached driver camera object holds the car's base
// position. In the garage menu and during loading the car never moves; in
// freeroam it does. The camera object persists between compositions, so we can
// sample it ~4 times a second even while a chase view is active.
static void*  s_motionObj = nullptr;
static float  s_motionPrev[3] = { 0.0f, 0.0f, 0.0f };
static bool   s_motionInit = false;
static DWORD  s_lastCarMoveMs = 0;
static DWORD  s_motionSampleMs = 0;

static bool MotionReadable(const void* p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    const uintptr_t end = (uintptr_t)p + n;
    const uintptr_t regionEnd = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    if (end <= regionEnd) return true;
    MEMORY_BASIC_INFORMATION mbi2{};
    if (!VirtualQuery((const void*)regionEnd, &mbi2, sizeof(mbi2))) return false;
    if (mbi2.State != MEM_COMMIT) return false;
    if (mbi2.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return true;
}

bool ScannerCarRecentlyMoving()
{
    const DWORD now = GetTickCount();
    if (now - s_motionSampleMs < 250)          // 4 Hz sampling
        return (now - s_lastCarMoveMs) < 3000;
    s_motionSampleMs = now;

    void* obj = s_camObj.load(std::memory_order_relaxed);
    if (obj && MotionReadable((const char*)obj + 0x540, 16))
    {
        float base[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        memcpy(base, (const char*)obj + 0x540, sizeof(base));
        if (!s_motionInit || s_motionObj != obj)
        {
            s_motionObj = obj;
            memcpy(s_motionPrev, base, sizeof(s_motionPrev));
            s_motionInit = true;
            s_lastCarMoveMs = now;          // fresh compose = actively in play
            return true;
        }
        float dx = base[0] - s_motionPrev[0];
        float dy = base[1] - s_motionPrev[1];
        float dz = base[2] - s_motionPrev[2];
        if (dx * dx + dy * dy + dz * dz > 0.0625f)   // moved > 0.25 m
        {
            memcpy(s_motionPrev, base, sizeof(s_motionPrev));
            s_lastCarMoveMs = now;
        }
    }
    return (now - s_lastCarMoveMs) < 3000;
}
bool ScannerCamEditable() { return s_camEditable.load(); }

// The tilt of the camera that is being composed right now. Each camera class
// keeps its own tilt, so switching from the cockpit to the hood camera does
// not carry the cockpit's pitch over.
float ScannerTiltRadians(const char* mode)
{
    const float kDeg2Rad = 3.14159265358979323846f / 180.0f;
    char car[64] = {0};
    bool incoming = false;
    ResolveActiveCar(car, sizeof(car), &incoming);
    if (!car[0]) return 0.0f;
    float tilt = 0;
    GetDriverSettingsCached(car, mode, nullptr, nullptr, nullptr, &tilt, nullptr, nullptr, nullptr);
    return tilt * kDeg2Rad;
}

// The camera class the player is looking through right now.
const char* ScannerActiveMode()
{
    static char buf[32];
    AcquireSRWLockExclusive(&s_modeLock);
    strncpy_s(buf, sizeof(buf), s_activeMode, _TRUNCATE);
    ReleaseSRWLockExclusive(&s_modeLock);
    return buf;
}

uint32_t ScannerModeGen() { return s_modeGen.load(std::memory_order_acquire); }

// Copy the confirmed car id into a caller buffer.
void ScannerCarIdTo(char* out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = 0;
    AcquireSRWLockExclusive(&s_carLock);
    strncpy_s(out, cap, s_car, _TRUNCATE);
    ReleaseSRWLockExclusive(&s_carLock);
    out[cap - 1] = 0;
}

const char* ScannerCar()
{
    static char buf[64];
    int mode = ScannerMode();
    if (mode == 2)
    {
        strcpy_s(buf, sizeof(buf), "GARAGE");
        return buf;
    }
    if (mode != 1)
    {
        // No driver camera composes in a chase/external view. Show the last
        // confirmed car's file name if we have one; otherwise still loading.
        if (s_lastCar[0])
        {
            strcpy_s(buf, sizeof(buf), s_lastCar);
            return buf;
        }
        strcpy_s(buf, sizeof(buf), "LOADING");
        return buf;
    }
    if (strcmp(s_car, "?") == 0)
    {
        // Do not show "(unknown)" when we already confirmed a car earlier:
        // between swaps the last confirmed car is the one being driven.
        // Shown with the usual "?" suffix because it is not certain.
        if (s_lastCar[0])
        {
            strcpy_s(buf, sizeof(buf), s_lastCar);
            return buf;
        }
        strcpy_s(buf, sizeof(buf), "(unknown)");
        return buf;
    }
    strcpy_s(buf, sizeof(buf), s_car);
    return buf;
}

const char* ScannerCarId()
{
    static char buf[64];
    AcquireSRWLockExclusive(&s_carLock);
    strcpy_s(buf, sizeof(buf), s_car);
    ReleaseSRWLockExclusive(&s_carLock);
    return buf;
}

const char* ScannerBindCar()
{
    return s_bindCar;
}

uint32_t ScannerCarGen() { return s_carGen.load(std::memory_order_acquire); }
bool ScannerCarCertain() { return s_carCertain.load(); }

void ScannerCameraCarActive(bool active) { s_cameraCarActive.store(active); }
bool ScannerCameraCarActive() { return s_cameraCarActive.load(); }



