// filehook_stub.cpp - no-op replacement for the ntdll file hook.
//
// The real file hook patched ntdll!NtCreateFile/NtOpenFile in the game
// process. That is textbook rootkit behaviour and is the single biggest
// antivirus trigger in this DLL. Its outputs are no longer consumed by the
// scanner (car identity now comes from the camera pointer graph and the
// chase config object), so the shipped build links these stubs instead of
// filehook.cpp. The full implementation stays in filehook.cpp for anyone
// building a diagnostic variant.
#include <windows.h>
#include <cstddef>
#include "scanner.h"

bool FileHookInstall() { return false; }

bool FileHookTakeIncomingCar(char*, size_t) { return false; }

bool FileHookTakeLastCarZip(char*, size_t) { return false; }

void FileHookResetIncomingCar() {}

void FileHookArmIncoming(bool) {}

bool FileHookLastNonTrafficCar(char*, size_t) { return false; }

void FileHookSetChaseActive(bool) {}

void FileHookSnapshotPlayerCar() {}
