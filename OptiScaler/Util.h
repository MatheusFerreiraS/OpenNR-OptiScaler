#pragma once
#include "SysUtils.h"

#include <filesystem>

#include <dxgi1_6.h>
#include <d3d11.h>
#include <d3d12.h>

namespace Util
{
struct MonitorInfo
{
    HMONITOR handle;
    int x;
    int y;
    int width;
    int height;
    RECT monitorRect;  // full monitor bounds
    RECT workRect;     // work area (taskbar excluded)
    std::wstring name; // e.g., \\.\DISPLAY1
};

struct Luid
{
    DWORD LowPart;
    LONG HighPart;

    auto operator<=>(const Luid&) const = default;
};

std::filesystem::path ExePath();
std::filesystem::path DllPath();
std::optional<std::filesystem::path> NvngxPath();
std::filesystem::path ReShadePath();

double MillisecondsNow();
std::wstring ToLower(std::wstring value);

HWND GetProcessWindow();
bool IsOverlaySwapchain(HWND hwnd, UINT width, UINT height);
bool GetFileVersion(std::wstring dllPath, version_t* fileVersionOut, version_t* productVersionOut = nullptr);
std::string GetFileVersionString(std::wstring dllPath);
bool IsSubpath(const std::filesystem::path& path, const std::filesystem::path& base);
bool GetRealWindowsVersion(OSVERSIONINFOW& osInfo);
std::string GetWindowsName(const OSVERSIONINFOW& os);
void GetExeInfo();
std::wstring GetWindowTitle(HWND hwnd);
std::optional<std::filesystem::path> FindFilePath(const std::filesystem::path& startDir,
                                                  const std::filesystem::path& fileName);
std::string WhoIsTheCaller(void* returnAddress);
HMODULE GetCallerModule(void* returnAddress);
std::filesystem::path ModulePath(HMODULE module);
MonitorInfo GetMonitorInfoForWindow(HWND hwnd);
MonitorInfo GetMonitorInfoForOutput(IDXGIOutput* pOutput);
int GetActiveRefreshRate(HWND hwnd);
bool CheckForRealObject(std::string functionName, IUnknown* pObject, IUnknown** ppRealObject);

// Warns when the object is a ReShade or Special K proxy
void WarnIfProxy(std::string functionName, IUnknown* pObject);

// Original object behind a ReShade 6.7+ proxy with a reference, nullptr when it isn't one
IUnknown* GetReShadeOriginal(IUnknown* pObject);

// The same without a reference (the proxy keeps the original alive), the object itself when it isn't a proxy
template <class T> T* BehindReShade(T* pObject)
{
    IUnknown* original = GetReShadeOriginal(pObject);
    T* result = nullptr;

    if (original == nullptr)
        return pObject;

    original->QueryInterface(IID_PPV_ARGS(&result));
    original->Release();

    if (result == nullptr)
        return pObject;

    result->Release();
    return result;
}
void GetDeviceRemovedReason(ID3D11Device* pDevice);
void GetDeviceRemovedReason(ID3D12Device* pDevice);

// For the device removed report: when the device was made, and the last features created and released
void NoteDevice(ID3D12Device* pDevice);
void NoteFeature(std::string what);
void LogDred(ID3D12Device* pDevice);
void EnableD3D12FaultDiagnostics();
void LoadProxyLibrary(const std::wstring& name, const std::wstring& optiPath, const std::wstring& overridePath,
                      HMODULE* memoryModule, HMODULE* loadedModule);

std::map<Luid, std::filesystem::path> GetDriverStore();
uint64_t GetTimestamp();

void SetFlagEnvVar(const wchar_t* name, bool enabled);

// Wine's version (ntdll's wine_get_version) when the game runs under Wine or Proton, else nullptr. Read once from
// ntdll's export table, so it works before DllMain's Wine check and past patches that hide the export.
const char* WineVersion();
// Wine's build id (wine_get_build_id), Proton's own name in it, or nullptr
const char* WineBuildId();
inline bool IsWine() { return WineVersion() != nullptr; }

template <typename T> void DelayedDestroy(std::unique_ptr<T> ptr)
{
    std::thread([p = std::move(ptr)]() mutable { std::this_thread::sleep_for(std::chrono::seconds(2)); }).detach();
}

}; // namespace Util

inline void ThrowIfFailed(HRESULT hr)
{
    if (FAILED(hr))
    {
        // Set a breakpoint on this line to catch DirectX API errors
        throw std::exception();
    }
}
