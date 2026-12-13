// filehook.cpp - inline trampoline hook on ntdll!NtCreateFile and ntdll!NtOpenFile.
//
// Unlike IAT patching (which an integrity checker can see), this patches the
// actual code inside ntdll.dll: the first 8 bytes of each entry point (the
// SSAT syscall-dispatch frame: mov r10,rcx; mov eax,<syscallid>; test byte
// ptr [7ffe0308h+3],1; jne skip; syscall; ret) are overwritten with a 5-byte
// JMP + 3 NOPs to our detour. Module IATs remain byte-identical to what FH6
// verifies.
//
// The first 8 bytes of each real API are preserved verbatim into an allocated
// trampoline, which jumps back into ntdll to the instruction AFTER the copied
// ones. Our detour does its observation then forwards to the trampoline.
//
// No machine code is disassembled at runtime - the copy-jump pattern works
// because every ntdll export begins with the same aligned hot-patch frame.
// If the expected 4C 8B D1 B8 frame is not present, we bail and leave ntdll
// untouched.
#include <windows.h>
#include <winternl.h>
#include <cwchar>
#include <cstring>
#include <set>
#include <vector>
#include <algorithm>
#include <string>
#include "scanner.h"

typedef NTSTATUS(NTAPI* NtCreateFileFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
                                        PLARGE_INTEGER, ULONG FileAttributes, ULONG ShareAccess,
                                        ULONG CreateDisposition, ULONG CreateOptions,
                                        PVOID EaBuffer, ULONG EaLength);
typedef NTSTATUS(NTAPI* NtOpenFileFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
                                      ULONG ShareAccess, ULONG OpenOptions);


static NtCreateFileFn s_realNtCreateFileT = nullptr;
static NtOpenFileFn   s_realNtOpenFileT   = nullptr;

static CRITICAL_SECTION s_lock;
static const int kRing = 64;
static wchar_t s_seen[kRing][MAX_PATH + 1];
static int s_ringIdx = 0;
static std::set<std::string> s_carCatalog;
static bool s_catalogBuilt = false;

static bool LowerZipBaseName(const wchar_t* file, char* out, size_t outCap)
{
    size_t i = 0;
    while (file[i] && file[i] != L'.')
    {
        if (i + 1 >= outCap) return false;
        wchar_t w = towlower(file[i]);
        out[i] = (char)((w >= 32 && w < 127) ? w : '?');
        i++;
    }
    if (i == 0) return false;
    out[i] = 0;
    return true;
}

static char s_lastCarZip[96] = {0};      // most recent car zip opened - bind-time identity
static char s_lastNonTrafficCar[96] = {0}; // last non-traffic car zip (player car at load)
static char s_playerCar[96] = {0};       // player car identified by shader burst (one-shot)
static volatile bool s_chaseActive = false;  // set by overlay when a chase camera is on screen
static int s_shaderBurst = 0;            // consecutive car-material shaders opened
static size_t s_diskZipCount = 0;        // total car zips shipped by the game

static void BuildCatalog()
{
    if (s_catalogBuilt) return;
    s_catalogBuilt = true;
    size_t fromTable = 0;
    for (size_t a = 0; a < kSeatAnchorCount; a++)
    {
        std::string n = kSeatAnchors[a].name;
        for (size_t i = 0; i < n.size(); i++) if (n[i] >= 'A' && n[i] <= 'Z') n[i] = (char)(n[i] + 32);
        if (s_carCatalog.insert(n).second) fromTable++;
    }
    // also enumerate media\Cars at the game root: every car zip shipped with the
    // game (including traffic + DLC) is a valid incoming-car identity, even if we
    // have no anchor data for it.
    size_t fromDisk = 0;
    wchar_t exePath[MAX_PATH] = {0};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH))
    {
        wchar_t* slash = wcsrchr(exePath, L'\\');
        if (slash)
        {
            *slash = 0;
            std::wstring glob = std::wstring(exePath) + L"\\media\\Cars\\*.zip";
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW(glob.c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE)
            {
                do
                {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    char base[128];
                    s_diskZipCount++;
                    if (LowerZipBaseName(fd.cFileName, base, sizeof(base)))
                        if (s_carCatalog.insert(base).second) fromDisk++;
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
    }
    SLog("filehook: claim catalog = %zu car names (%zu anchor-table + %zu on-disk) - every one of the %zu car zips in media\\Cars\n",
         s_carCatalog.size(), fromTable, fromDisk, s_diskZipCount);
}

static char s_pendingName[64] = {0};
static bool s_claimed = false;
static DWORD s_claimTick = 0;
// a claim is valid for two minutes: long enough to survive any load, short
// enough that it can never leak into an unrelated swap later on.
static const DWORD kClaimTtlMs = 120000;

// Arming gates CAPTURE only (out-of-car loading windows). A pending claim is
// NOT discarded when the window ends or the camera rebinds - the scanner takes
// it whenever it can and the claim expires on its own if it is never taken.
// The out-of-car claim window is armed by the scanner on mode 1/2 -> 0
// transitions (a swap/garage window). The boot window is NOT claimed from
// process start: at launch the game opens a placeholder/init car zip first
// (NUL_CAR_00 / ACU_IntegraR_01) which is not the car being driven. The
// boot car is identified at camera rebind instead (learned anchor / catalog).
static bool s_armed = false;
static void FileHookArm(bool on) { s_armed = on; }

static const char* kCarDenyList[] = { "nul_car_00" };   // placeholder/init car, not an actual car

static void RememberLastCarZip(const char* lower)
{
    for (size_t i = 0; i < sizeof(kCarDenyList) / sizeof(kCarDenyList[0]); i++)
        if (strcmp(lower, kCarDenyList[i]) == 0) return;
    if (s_carCatalog.find(lower) != s_carCatalog.end())
        strcpy_s(s_lastCarZip, sizeof(s_lastCarZip), lower);
}

static bool TryClaimIncoming(const char* lower)
{
    if (!s_armed || s_claimed) return false;
    if (s_carCatalog.find(lower) == s_carCatalog.end()) return false;
    // Traffic/ambient cars are not the player's car. The suffix is a universal
    // naming convention in the shipped zips, so exclude them everywhere.
    if (strstr(lower, "_traffic_") != nullptr) return false;
    // The game loads a placeholder "null" car during engine init - it is not a real
    // car and must never promote one. It is the only placeholder zip the game ships.
    for (size_t i = 0; i < sizeof(kCarDenyList) / sizeof(kCarDenyList[0]); i++)
        if (strcmp(lower, kCarDenyList[i]) == 0) return false;
    strcpy_s(s_pendingName, sizeof(s_pendingName), lower);
    s_claimed = true;
    s_claimTick = GetTickCount();
    SLog("filehook: claimed incoming car %s (in out-of-car window)\n", lower);
    return true;
}

static bool s_init = false;

static bool ExtractCarToken(const wchar_t* lowerPath, char* outToken, size_t outCap)
{
    const wchar_t* p = wcsstr(lowerPath, L"media\\cars\\");
    if (!p) return false;
    p += wcslen(L"media\\cars\\");
    size_t i = 0;
    while (i + 1 < outCap && p[i] && p[i] != L'.' && p[i] != L'/' && p[i] != L'\\')
    {
        outToken[i] = (char)p[i];
        i++;
    }
    if (i == 0) return false;
    outToken[i] = 0;
    return true;
}

static bool ExtractCarPath(const wchar_t* wpath, int nameLenBytes, wchar_t* outName, size_t outCap)
{
    if (!wpath || outCap < 32) return false;
    int n = nameLenBytes / 2;
    if (n < 10) return false;
    if (n >= (int)outCap) n = (int)outCap - 1;
    if (n > 4096) n = 4096;
    for (int i = 0; i < n; i++)
    {
        wchar_t w = wpath[i];
        if (w == 0) { n = i; break; }
        outName[i] = (wchar_t)towlower(w);
    }
    outName[n] = 0;
    return wcsstr(outName, L"media\\cars\\") != nullptr;
}

static bool AlreadySeen(const wchar_t* path)
{
    EnterCriticalSection(&s_lock);
    for (int i = 0; i < kRing; i++)
        if (s_seen[i][0] && wcscmp(s_seen[i], path) == 0) { LeaveCriticalSection(&s_lock); return true; }
    LeaveCriticalSection(&s_lock);
    return false;
}

static void Remember(const wchar_t* path)
{
    EnterCriticalSection(&s_lock);
    wcsncpy_s(s_seen[s_ringIdx], MAX_PATH + 1, path, _TRUNCATE);
    s_ringIdx = (s_ringIdx + 1) % kRing;
    LeaveCriticalSection(&s_lock);
}

static void LogCarPath(const char* op, const wchar_t* wpath, int nameLenBytes)
{
    wchar_t wide[MAX_PATH + 1];
    if (!ExtractCarPath(wpath, nameLenBytes, wide, MAX_PATH + 1)) return;

    if (!s_catalogBuilt) BuildCatalog();

    // The local player's car is loaded with a FULL set of material shaders
    // (car_carbonfiber, car_glass, car_mirror, ... - 8+ in a row). Other
    // players' cars stream in with only wheels/tires and 0-1 isolated shaders.
    // Count consecutive car-material shaders; when a burst reaches the
    // threshold while a chase camera is active, the last non-traffic car is
    // the player's. Check this FIRST: the library shader path still yields a
    // token ("_library"), so it would be swallowed by the car branch below.
    bool isCarMaterialShader = wcsstr(wide, L"_library\\shaders\\car_") != nullptr &&
                               wcsstr(wide, L".zip") != nullptr;
    if (isCarMaterialShader)
    {
        // The local player's car opens a FULL set of material shaders
        // (car_carbonfiber, car_glass, car_mirror, ... - 8+ in a row).
        // Other players' cars stream in with only wheels/tires and 0-1
        // isolated shaders, so they never reach the threshold. Count
        // regardless of chase state: during a car-swap menu the chase camera
        // briefly clears (s_chaseActive == false) exactly when the player's
        // shaders load, so gating on it would miss the burst entirely.
        s_shaderBurst++;
        if (s_shaderBurst >= 4 && s_lastNonTrafficCar[0])
        {
            if (strcmp(s_playerCar, s_lastNonTrafficCar) != 0)
            {
                strcpy_s(s_playerCar, sizeof(s_playerCar), s_lastNonTrafficCar);
                SLog("filehook: player car (shader burst) %s\n", s_playerCar);
            }
        }
    }

    char tok[96];
    if (ExtractCarToken(wide, tok, sizeof(tok)))
    {
        // A non-library car zip resets the shader burst - it becomes the
        // candidate for the player's car if the following shaders confirm it.
        // Deny-listed placeholders (nul_car_00) are never the player's car.
        bool isDenied = false;
        for (size_t i = 0; i < sizeof(kCarDenyList) / sizeof(kCarDenyList[0]); i++)
            if (strcmp(tok, kCarDenyList[i]) == 0) { isDenied = true; break; }
        bool isTraffic = (strstr(tok, "_traffic_") != nullptr);
        bool isKnownCar = (s_carCatalog.find(tok) != s_carCatalog.end());
        if (!isTraffic && isKnownCar && !isDenied)
        {
            // Candidate for the shader-burst player-car detector. The burst
            // confirms it only when the full material-shader set loads.
            strcpy_s(s_lastNonTrafficCar, sizeof(s_lastNonTrafficCar), tok);
            s_shaderBurst = 0;

        }
        RememberLastCarZip(tok);
        TryClaimIncoming(tok);
    }

    if (AlreadySeen(wide)) return;
    Remember(wide);
    char narrow[MAX_PATH + 1];
    size_t i = 0;
    for (; i < MAX_PATH && wide[i]; i++)
        narrow[i] = (wide[i] >= 32 && wide[i] < 127) ? (char)wide[i] : '?';
    narrow[i] = 0;
    SLog("filehook: %s %s\n", op, narrow);
}

static NTSTATUS NTAPI HookNtCreateFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
                                       PIO_STATUS_BLOCK IoStatusBlock, PLARGE_INTEGER AllocationSize, ULONG FileAttributes,
                                       ULONG ShareAccess, ULONG CreateDisposition, ULONG CreateOptions, PVOID EaBuffer,
                                       ULONG EaLength)
{
    if (ObjectAttributes && ObjectAttributes->ObjectName && ObjectAttributes->ObjectName->Buffer)
        LogCarPath("CreateFile", ObjectAttributes->ObjectName->Buffer, (int)ObjectAttributes->ObjectName->Length);

    return s_realNtCreateFileT(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, AllocationSize,
                               FileAttributes, ShareAccess, CreateDisposition, CreateOptions, EaBuffer, EaLength);
}

static NTSTATUS NTAPI HookNtOpenFile(PHANDLE FileHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
                                     PIO_STATUS_BLOCK IoStatusBlock, ULONG ShareAccess, ULONG OpenOptions)
{
    if (ObjectAttributes && ObjectAttributes->ObjectName && ObjectAttributes->ObjectName->Buffer)
        LogCarPath("OpenFile", ObjectAttributes->ObjectName->Buffer, (int)ObjectAttributes->ObjectName->Length);

    return s_realNtOpenFileT(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock, ShareAccess, OpenOptions);
}

// Patch `entry` to jmp to `hook`, preserving the first `nBytes` bytes into a
// trampoline which jmps back to `entry + nBytes`.
// Both ntdll APIs use the same 4C 8B D1 B8 frame on Windows 10/11, so an
// 8-byte copy is sufficient and safe.
static bool PatchNtdllEntryPoint(const char* name, FARPROC hook, FARPROC* outTrampoline)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!nt) { SLog("filehook: ntdll.dll not found\n"); return false; }
    void* entry = (void*)GetProcAddress(nt, name);
    if (!entry) { SLog("filehook: %s not exported by ntdll.dll\n", name); return false; }

    // Frame check: first bytes must be the SSAT hot-patch frame of ntdll
    const unsigned char* e = (const unsigned char*)entry;
    if (e[0] != 0x4C || e[1] != 0x8B || e[2] != 0xD1 || e[3] != 0xB8)
    {
        SLog("filehook: %s prologue mismatch (%02x %02x %02x %02x) - leaving ntdll untouched\n",
             name, e[0], e[1], e[2], e[3]);
        return false;
    }

    // Copy the whole SSAT frame: mov r10,rcx (3) + mov eax,<id> (5) + test byte ptr [7ffe0308],1 (8)
    const int kCopy = 16;
    void* tramp = VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) { SLog("filehook: VirtualAlloc failed\n"); return false; }

    memcpy(tramp, entry, kCopy);

    // trampoline tail: absolute jmp to entry + kCopy  (FF 25 00 00 00 00 + addr8)
    BYTE* tail = (BYTE*)tramp + kCopy;
    tail[0] = 0xFF; tail[1] = 0x25; tail[2] = 0x00; tail[3] = 0x00; tail[4] = 0x00; tail[5] = 0x00;
    {
        UINT64 target = (UINT64)entry + kCopy;
        memcpy(tail + 6, &target, 8);
    }

    // patch entry with absolute jmp to the hook (FF 25 00 00 00 00 + addr8), 14 bytes
    DWORD oldProtect = 0;
    if (!VirtualProtect(entry, kCopy, PAGE_EXECUTE_READWRITE, &oldProtect))
    {
        VirtualFree(tramp, 0, MEM_RELEASE);
        SLog("filehook: VirtualProtect failed on %s\n", name);
        return false;
    }
    BYTE patch[16];
    patch[0] = 0xFF; patch[1] = 0x25; patch[2] = 0x00; patch[3] = 0x00; patch[4] = 0x00; patch[5] = 0x00;
    {
        UINT64 hk = (UINT64)hook;
        memcpy(patch + 6, &hk, 8);
    }
    patch[14] = 0x90; patch[15] = 0x90;  // fill the remaining 2 bytes - no partial-instruction residues
    memcpy(entry, patch, sizeof(patch));
    // entry+14 already had value 0x01 (last byte of the test instruction) and is within the copied frame;
    // we don't need to restore it - the trampoline preserves the ORIGINAL bytes for its own jump-back.
    VirtualProtect(entry, kCopy, oldProtect, nullptr);

    *outTrampoline = (FARPROC)tramp;
    return true;
}

void FileHookArmIncoming(bool on) { FileHookArm(on); }
void FileHookSetChaseActive(bool on) { s_chaseActive = on; }

// Snapshot the last non-traffic car as the player's car. Called by the overlay
// at the chase-camera deactivation edge during a swap: the player's car zip is
// opened immediately before that edge, while other players' cars stream in
// only after the camera reactivates.
void FileHookSnapshotPlayerCar()
{
    if (!s_lastNonTrafficCar[0]) return;
    strcpy_s(s_playerCar, sizeof(s_playerCar), s_lastNonTrafficCar);
    SLog("filehook: player car (swap edge) %s\n", s_playerCar);
}

bool FileHookLastNonTrafficCar(char* out, size_t outCap)
{
    if (outCap == 0 || !s_playerCar[0]) return false;
    strcpy_s(out, outCap, s_playerCar);
    s_playerCar[0] = 0;   // consume
    return true;
}

bool FileHookTakeLastCarZip(char* out, size_t outCap)
{
    if (outCap == 0 || !s_lastCarZip[0]) return false;
    strcpy_s(out, outCap, s_lastCarZip);
    return true;
}

bool FileHookTakeIncomingCar(char* out, size_t outCap)
{
    if (!s_claimed || outCap == 0) return false;
    DWORD age = GetTickCount() - s_claimTick;
    if (age > kClaimTtlMs)
    {
        s_claimed = false;
        s_pendingName[0] = 0;
        SLog("filehook: stale incoming-car claim dropped\n");
        return false;
    }
    strcpy_s(out, outCap, s_pendingName);
    memset(s_pendingName, 0, sizeof(s_pendingName));
    s_claimed = false;
    return true;
}

void FileHookResetIncomingCar()
{
    s_claimed = false;
    s_pendingName[0] = 0;
}

static int s_installState = -1;   // -1 = not tried, 0 = failed, 1 = installed
bool FileHookInstall()
{
    if (s_installState != -1) return s_installState == 1;

    if (!s_init)
    {
        InitializeCriticalSection(&s_lock);
        for (int i = 0; i < kRing; i++) s_seen[i][0] = 0;
        s_ringIdx = 0;
        s_init = true;
    }

    bool ok1 = PatchNtdllEntryPoint("NtCreateFile", (FARPROC)(void*)HookNtCreateFile, (FARPROC*)&s_realNtCreateFileT);
    bool ok2 = PatchNtdllEntryPoint("NtOpenFile",   (FARPROC)(void*)HookNtOpenFile,   (FARPROC*)&s_realNtOpenFileT);

    SLog("filehook: NtCreateFile patch %s, NtOpenFile patch %s\n",
         ok1 ? "OK" : "FAILED", ok2 ? "OK" : "FAILED");
    s_installState = (ok1 || ok2) ? 1 : 0;
    return s_installState == 1;
}
