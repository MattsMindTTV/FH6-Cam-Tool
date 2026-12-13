// dxgi.dll - tiny loader for FH6 Cam Tool.
//
// The game's import table asks the Windows loader for "dxgi.dll" before any
// application DLL can run. This module exists only to satisfy that name:
//   - it forwards the three DXGI factory exports to the real System32 DXGI,
//   - on the first frame of forzahorizon6.exe it loads FH6CamTool.dll from the
//     same folder. That payload is the actual tool.
//
// It is NOT a copy of the game's DXGI and it contains none of the tool logic.
// Updating the tool means replacing FH6CamTool.dll; this loader stays put.
#include <windows.h>
#include <cstdio>
#include <cwchar>
#include <cstdint>

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

typedef HRESULT (WINAPI *CreateDXGIFactoryFn)(REFIID, void**);
typedef HRESULT (WINAPI *CreateDXGIFactory1Fn)(REFIID, void**);
typedef HRESULT (WINAPI *CreateDXGIFactory2Fn)(UINT, REFIID, void**);

static HMODULE RealDXGI()
{
    static HMODULE h = nullptr;
    if (!h)
    {
        // The System32-only search is important: a plain LoadLibraryW would
        // find this very file in the game folder and recurse.
        h = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!h)
        {
            wchar_t sys[MAX_PATH];
            UINT n = GetSystemDirectoryW(sys, MAX_PATH);
            if (n && n + 10 < MAX_PATH)
            {
                wcscpy(sys + n, L"\\dxgi.dll");
                h = LoadLibraryExW(sys, nullptr, 0);
            }
        }
    }
    return h;
}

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

// Only act inside the game. The loader is present in any process that loads
// the game folder's dxgi.dll (normally just the game, but be safe).
static bool IsGameProcess()
{
    wchar_t exe[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    const wchar_t* name = exe;
    for (const wchar_t* p = exe; *p; ++p)
        if (*p == L'\\' || *p == L'/') name = p + 1;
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

static void LoaderLog(const wchar_t* text)
{
    wchar_t self[MAX_PATH];
    HMODULE selfMod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&LoaderLog, &selfMod))
        return;
    DWORD n = GetModuleFileNameW(selfMod, self, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    wchar_t* slash = wcsrchr(self, L'\\');
    if (!slash) return;
    *slash = 0;

    wchar_t path[MAX_PATH];
    _snwprintf(path, MAX_PATH - 1, L"%s\\fh6camtool_loader.log", self);
    path[MAX_PATH - 1] = 0;

    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    char buf[1024];
    int len = WideCharToMultiByte(CP_UTF8, 0, text, -1, buf, (int)sizeof(buf) - 1,
                                  nullptr, nullptr);
    if (len > 0)
    {
        DWORD wrote = 0;
        WriteFile(h, buf, (DWORD)(len - 1), &wrote, nullptr);
        WriteFile(h, "\r\n", 2, &wrote, nullptr);
    }
    CloseHandle(h);
}

static DWORD WINAPI LoadPayloadThread(LPVOID)
{
    // Let the process loader lock clear. The payload's DllMain creates the
    // tool's own worker thread and returns immediately.
    Sleep(50);

    wchar_t self[MAX_PATH];
    HMODULE selfMod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&LoadPayloadThread, &selfMod))
    {
        LoaderLog(L"cannot resolve loader module");
        return 0;
    }
    DWORD n = GetModuleFileNameW(selfMod, self, MAX_PATH);
    if (!n || n >= MAX_PATH)
    {
        LoaderLog(L"cannot resolve loader path");
        return 0;
    }

    wchar_t* slash = wcsrchr(self, L'\\');
    if (!slash) return 0;
    *slash = 0;

    wchar_t payload[MAX_PATH];
    _snwprintf(payload, MAX_PATH - 1, L"%s\\FH6CamTool.dll", self);
    payload[MAX_PATH - 1] = 0;

    HMODULE h = LoadLibraryExW(payload, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!h)
    {
        wchar_t msg[900];
        _snwprintf(msg, 899, L"payload load failed: %s (error %lu)",
                   payload, GetLastError());
        msg[899] = 0;
        LoaderLog(msg);
    }
    else
    {
        LoaderLog(L"payload loaded");
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hinst);
        if (!IsGameProcess()) return TRUE;
        CreateThread(nullptr, 0, LoadPayloadThread, nullptr, 0, nullptr);
    }
    return TRUE;
}
