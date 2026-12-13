// xinputproxy.cpp - XInput forwarding exports for the xinput1_3.dll proxy.
//
// The game imports XINPUT1_3.dll by ORDINAL (2 = XInputGetState,
// 4 = XInputGetCapabilities). This proxy provides every XInput export at the
// same ordinal as the real DLL (see xinput1_3.def) and forwards each call to
// System32\xinput1_3.dll, so controllers behave exactly like stock.
//
// It is NOT a copy of the real DLL and it contains none of the tool logic -
// the tool itself lives in fh6proxy.cpp / scanner.cpp / overlay.cpp, which
// are linked into the same file.
#include <windows.h>
#include <cwchar>

static HMODULE RealXInput()
{
    static HMODULE h = nullptr;
    if (h) return h;

    // ALWAYS resolve by FULL PATH. Loading by bare name would find THIS file
    // (xinput1_3.dll in the game folder) and recurse into our own exports.
    wchar_t sys[MAX_PATH] = {0};
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    if (n && n + 16 < MAX_PATH)
    {
        wcscat(sys, L"\\xinput1_3.dll");
        h = LoadLibraryExW(sys, nullptr, 0);
    }
    if (!h) return h;

    // Safety net: never return ourselves.
    HMODULE self = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)&RealXInput, &self) && self == h)
    {
        FreeLibrary(h);
        h = nullptr;
    }
    return h;
}

template <typename Fn>
static Fn Real(const char* name)
{
    HMODULE h = RealXInput();
    return h ? (Fn)(void*)GetProcAddress(h, name) : (Fn)nullptr;
}

// ERROR_DEVICE_NOT_CONNECTED - what the real DLL returns for a missing pad.
static const DWORD kNotConnected = 1167;

extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID);

extern "C" __declspec(dllexport) void WINAPI XInputEnable(BOOL enable)
{
    typedef void (WINAPI* Fn)(BOOL);
    static Fn f = nullptr;
    if (!f) f = Real<Fn>("XInputEnable");
    if (f) f(enable);
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetState(DWORD idx, void* state)
{
    typedef DWORD (WINAPI* Fn)(DWORD, void*);
    static Fn f = nullptr;
    if (!f) f = Real<Fn>("XInputGetState");
    return f ? f(idx, state) : kNotConnected;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputSetState(DWORD idx, void* vibration)
{
    typedef DWORD (WINAPI* Fn)(DWORD, void*);
    static Fn f = nullptr;
    if (!f) f = Real<Fn>("XInputSetState");
    return f ? f(idx, vibration) : kNotConnected;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetCapabilities(DWORD idx, DWORD flags, void* caps)
{
    typedef DWORD (WINAPI* Fn)(DWORD, DWORD, void*);
    static Fn f = nullptr;
    if (!f) f = Real<Fn>("XInputGetCapabilities");
    return f ? f(idx, flags, caps) : kNotConnected;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetBatteryInformation(DWORD idx, BYTE type, void* battery)
{
    typedef DWORD (WINAPI* Fn)(DWORD, BYTE, void*);
    static Fn f = nullptr;
    if (!f) f = Real<Fn>("XInputGetBatteryInformation");
    return f ? f(idx, type, battery) : kNotConnected;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetKeystroke(DWORD idx, DWORD reserved, void* keystroke)
{
    typedef DWORD (WINAPI* Fn)(DWORD, DWORD, void*);
    static Fn f = nullptr;
    if (!f) f = Real<Fn>("XInputGetKeystroke");
    return f ? f(idx, reserved, keystroke) : kNotConnected;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetDSoundAudioDeviceGuids(DWORD idx, GUID* render, GUID* capture)
{
    typedef DWORD (WINAPI* Fn)(DWORD, GUID*, GUID*);
    static Fn f = nullptr;
    if (!f) f = Real<Fn>("XInputGetDSoundAudioDeviceGuids");
    return f ? f(idx, render, capture) : kNotConnected;
}
