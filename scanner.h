// FH6 Cam Tool - in-process implementation.
//
// Everything (UI, scanner, vtable hook) lives inside the game process via a
// dxgi.dll proxy loaded from the game folder. The hook hands the scanner the
// live camera pointer each frame (zero memory scanning), and a custom panel
// thread draws the X/Y/Z/T sliders. The panel is borderless + semi-transparent
// + always-on-top; keyboard/focus stay in the game.
#pragma once
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <string>
#include <atomic>

// True once the overlay has initialised the scanner and loaded the per-car
// settings. The camera hook forwards straight to the game until then: it can
// run on the game's compose thread before the overlay thread has started, and
// touching half-initialised state is a startup crash on slower PCs.
extern std::atomic<bool> g_toolReady;

bool    ScannerInit(FILE* log);
void    ScannerShutdown();
void    ScannerLateInit();           // spawn the worker thread (called from the DLL)
bool    ScannerStockLF(const char* car, float out[3]);
bool    ScannerStockRF(const char* car, float out[3]);

// --- camera modes -----------------------------------------------------------
// The game shows exactly ONE camera at a time and names its own class inside
// the camera object ("Driver" = the interior views, split by the tool into
// "Dash" and "Cockpit"; "Hood", "BumperHigh", ...). That class is the key of
// every per-camera setting: the user edits the camera they are actually
// looking through, and each camera keeps its own numbers.
void        ScannerReadCameraMode(void* obj, char* out, size_t cap);  // splits interior views
const char* ScannerActiveMode();     // the camera class on screen right now
uint32_t    ScannerModeGen();        // bumped whenever the active mode changes

// --- per (car, camera mode) settings ---------------------------------------
// The scanner owns them: they drive the camera every frame, so they have to
// live next to it. x/y/z/tilt are the user's half, bx/by/bz the game's half
// (what the car's XML override already bakes in).
bool    ScannerSettingsGet(const char* car, const char* mode, float* x, float* y, float* z, float* tilt);
// Last saved (non-zero) slider state for LOAD / resume. Live x/y/z/tilt are
// overwritten by ZERO/drags for the active camera, so the saved snapshot is
// kept separately and is never clobbered by a temporary zero.
bool    ScannerSettingsSavedGet(const char* car, const char* mode, float* x, float* y, float* z, float* tilt);
void    ScannerSettingsSet(const char* car, const char* mode, float x, float y, float z, float tilt);
void    ScannerSetCarFromToken(const char* token);   // set current car (player car at loading boundary)
// Consistent snapshot of (car, carGen, mode, modeGen) for the watchdog so a
// car/mode change can never mix one identity's gens with another's strings.
bool    ScannerSnapshotCarMode(char* car, size_t carCap, char* mode, size_t modeCap,
                               uint32_t* carGen, uint32_t* modeGen);
void    ScannerNoteBoundCarId(const char* token);    // fast path: same id as already bound -> no-op
void    ScannerSetCameraObjectEx(void* obj, const char* mode); // compose hook entry with cached mode
void    ScannerSetCarFromAnchor(uint32_t bits, float anchorY, float anchorZ);  // set car from driver-cam seat anchor (view-independent)
void    ScannerCameraCarActive(bool active);   // true when chase camera car id is authoritative
bool    ScannerCameraCarActive();

void    ScannerSettingsForget(const char* car, const char* mode);
void    ScannerSettingsForgetCar(const char* car);   // remove every camera mode's settings for a car
void    ScannerSettingsBakedSet(const char* car, const char* mode, float bx, float by, float bz, float bt);
void    ScannerSettingsBakedUpdatePos(const char* car, const char* mode, float bx, float by, float bz);
bool    ScannerSettingsBakedGet(const char* car, const char* mode, float* bx, float* by, float* bz,
                                float* bt, bool* btValid);
void    ScannerSettingsLoad();
void    ScannerSettingsSave();

// The position the game SHIPPED a locator at, and the position the override
// XML currently holds for it.
bool    ScannerStockLocator(const char* car, const char* locator, float out[3]);
bool    ScannerCurrentLocator(const char* car, const char* locator, float out[3]);
// The car locator a camera class reads its position from - taken from the
// game's own camera definition table, so it never has to be hard-coded.
bool    ScannerClassLocator(const char* mode, char* out, size_t cap);

// The car's own camera definition table (game data).
bool    DiscoverClassLocator(const char* mode, char* out, size_t cap);

bool    ScannerInCar();              // camera detected
// Which chase camera the hook last saw compose: 0=none, 1=FollowLow, 2=FollowHigh.
// Stays valid for ~600 ms after the last compose so a slow frame can't flicker.
int     ProxyChaseVariant();
void*   ProxyChaseCameraObject();     // live follow-camera object (world-position car detection)
// Chase config-object vtables (discovered at runtime) and per-variant tilt.
extern uintptr_t g_chaseVtable[2];          // [0]=Low, [1]=High
extern uintptr_t g_chaseCfgObj[2];          // exact config objects (identity guard)
extern int      g_chaseVtStart;             // index in discovered vtables where chase family begins
float   OverlayChaseTiltRadians(int variant);
void    OverlayChasePreCompose(void* cam, const char* mode);  // apply saved chase offsets before the game composes (no jump)
void    OverlayChaseWriteConfig(void* cfg);                  // write edited fields to the LIVE compose object
extern "C" void ChaseLerpWrite(void* cur, void* tgt);         // write edited fields into both sides of a transition lerp
bool    ProxyInstallLerpHook();                              // detour the camera transition lerp (same-frame, no jump)
bool    ProxyPatchChaseVtable(void* camObj);   // surgical: patch one validated chase camera vtable slot 0x60
bool    ProxyPatchChaseThunks();               // find chase-compose vtables by their runtime thunk signature
bool    ProxyPatchConfigVtable(void* cfgObj);  // naked-forwarder hook on the chase config object's compose slot
void    ProxyUnhookConfigVtables();            // restore originals (leave car / garage)
void    ProxySuspendCameraVtables();           // restore driver vtables during a car swap
void    ProxyResumeCameraVtables();            // re-install driver vtables after a swap
bool    ProxyInstallInlineHook(void* camObj);  // permanent code detour on the chase compose thunk (instant, no jump)
uint32_t ScannerLastComposeTick();  // GetTickCount() of the last camera compose (0 = never)
bool     ScannerCarRecentlyMoving(); // true if the cached driver camera's car moved in the last 3 s
void    ScannerSetTrackedBase(float bx, float by, float bz);  // after an XML rewrite
bool    ScannerCamEditable();        // camera is bound to the confirmed car -> offsettable
const char* ScannerCar();            // display text: car name, "(unknown)" or "LOADING"
const char* ScannerCarId();           // confirmed car id (no display text)
const char* ScannerBindCar();         // car file name from the zip opened at camera bind
const char* ScannerLastCar();         // last confirmed car file name (persisted)
void    ScannerCarIdTo(char* out, size_t cap);
uint32_t ScannerCarGen();             // bumped on every confirmed car change
bool    ScannerCarCertain();         // false = name guessed from a tie-break
                                       //         than the confirmed one (offsets dropped)

float    ScannerTiltRadians(const char* mode);  // pitch of that camera (0 when off)
bool     ScannerIsCameraObject(void* obj, const char* mode);  // guard for the hook
void     SetCameraObject(void* obj); // called by the proxy hook every frame

struct SeatAnchor { const char* name; float lfX, lfY, lfZ, rfX, rfY, rfZ; };
extern const SeatAnchor kSeatAnchors[];   // defined in scanner.cpp
extern const size_t kSeatAnchorCount;

// Early-startup diagnostics: writes to fh6camtool_startup.log (opened at
// module load, unbuffered, plain WriteFile). Use it around anything that runs
// before the overlay's own log exists - if the game crashes early, the last
// marker in that file is the only evidence.
void    ProxyDiag(const char* text);
bool    ScannerLogReady();          // the overlay's fh6camtool.log is open

void    ScannerSnapToStock();       // remove a loaded XML bake from the live camera

// Per-car camera base table (driver entries). The overlay locates the table;
// scanner patches/primes the driver-mode slots and keeps them in sync.
int     ScannerInstallDriverBaseTable(uintptr_t tableAddr, const char* car);
void    ScannerClearDriverBaseTable();
// Implemented in overlay.cpp: ask the table scanner to find the per-car base
// table using a driver-camera slot's stock triplet (for cars with driver-only
// saved edits, where no chase scan would otherwise trigger).
void    OverlayRequestDriverBaseTableScan(int slotFloatIndex, float x, float y, float z);
// Implemented in overlay.cpp: true when the loaded car has nonzero chase
// deltas (saved edits that need the per-car chase table slots patched).
bool    OverlayChaseHasEdits();

bool    ScannerFolderWritable(const char* folder);  // probe file create+delete
std::string ScannerDataDir(bool create);             // game folder, or %LOCALAPPDATA%\FH6CamTool
// Per-car data files live in <data dir>\mediapc\Cars\<Car>\<fileName>.
std::string ScannerCarDataPath(const char* car, const char* fileName);
// Recover the lowercase car token from a per-car data file path (new layout
// or legacy root "<legacyPrefix><car>.txt").
std::string ScannerCarFromCarFilePath(const std::string& path, const char* legacyPrefix);
// Move legacy game-root "<legacyPrefix><car>.txt" files into per-car folders.
void    ScannerMigrateLegacyCarFiles(const char* legacyPrefix, const char* newName);
std::string ScannerGameDir();                        // game folder (8.3-safe ANSI path)
bool    ScannerEnsureMediappcCarsDir(); // create mediapc\Cars if missing (never deletes)
bool    FileHookInstall();             // ntdll SSAT trampoline hook on NtCreateFile/NtOpenFile (call once at module load)
bool    FileHookTakeIncomingCar(char* out, size_t outCap);
bool    FileHookTakeLastCarZip(char* out, size_t outCap);   // takes a pending incoming-car claim
                                       // (captured in an out-of-car window, persists across
                                       //  mode flips, expires after 2 min)
void    FileHookResetIncomingCar();                          // explicit drop of a pending claim
void    FileHookArmIncoming(bool on);                          // arming gates capture only
bool    FileHookLastNonTrafficCar(char* out, size_t outCap);   // consume player car from shader-burst detection
void    FileHookSetChaseActive(bool on);                        // gate shader-burst detection to chase views
void    FileHookSnapshotPlayerCar();                            // capture last non-traffic car as player's (swap edge)
void    SLog(const char* fmt, ...);    // shared logger (opened on overlay init)

// Panel UI entry point (defined in overlay.cpp). The proxy creates this as a
// thread once the game is up.
DWORD WINAPI OverlayThreadMain(LPVOID param);
