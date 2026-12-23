// The 32-bit proxies' own logic with fake devices (no GPU, no host): the game's D3DPRESENT_PARAMETERS after a create or
// a reset. Built for x86 with the D3D9
// proxy inside. The windows are on a desktop of their own, so nothing shows. tools\test-x86-bridge.cmd runs it.
#include "../tools/dx9-x86/proxy.cpp"

namespace
{
int failures = 0;
void Expect(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failures += !ok;
}
void Pump()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageW(&msg);
}
struct FakeCom
{
    void** table;
};

void* resetTable[134] {};
FakeCom fakeDevice { resetTable };
D3DPRESENT_PARAMETERS seen {};
HRESULT STDMETHODCALLTYPE FakeReset(IDirect3DDevice9*, D3DPRESENT_PARAMETERS* params)
{
    seen = *params;
    params->BackBufferCount = 1;
    return D3D_OK;
}
HRESULT STDMETHODCALLTYPE FakeCreate(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS* params,
                                     IDirect3DDevice9**)
{
    seen = *params;
    return D3DERR_INVALIDCALL;
}
HWND Window(DWORD style, int width, int height)
{
    return CreateWindowW(L"STATIC", L"", style, 40, 40, width, height, nullptr, nullptr, nullptr, nullptr);
}
D3DPRESENT_PARAMETERS Fullscreen(HWND window)
{
    D3DPRESENT_PARAMETERS params {};
    params.BackBufferWidth = 1280;
    params.BackBufferHeight = 720;
    params.hDeviceWindow = window;
    params.FullScreen_RefreshRateInHz = 60;
    params.PresentationInterval = D3DPRESENT_INTERVAL_TWO;
    return params;
}
bool Kept(const D3DPRESENT_PARAMETERS& params)
{
    return !params.Windowed && params.FullScreen_RefreshRateInHz == 60 &&
           params.PresentationInterval == D3DPRESENT_INTERVAL_TWO;
}

void Parameters()
{
    create9 = FakeCreate;
    reset9 = FakeReset;
    const auto device = reinterpret_cast<IDirect3DDevice9*>(&fakeDevice);
    const HWND window = Window(WS_OVERLAPPEDWINDOW | WS_VISIBLE, 800, 600);
    auto params = Fullscreen(window);
    HookCreate(nullptr, 0, D3DDEVTYPE_HAL, window, 0, &params, nullptr);
    Expect(seen.Windowed && Kept(params), "create: made windowed, the game's struct is as it asked");
    HookReset(device, &params);
    Expect(seen.Windowed && Kept(params) && params.BackBufferCount == 1,
           "reset: made windowed, the game's struct is as it asked, with what D3D9 wrote");
    HookReset(device, &params);
    Pump();
    RECT rect {}, whole {};
    GetWindowRect(window, &rect);
    GetWindowRect(GetDesktopWindow(), &whole);
    Expect(EqualRect(&rect, &whole) && bridge.Interval(device) == 2,
           "a second reset with the same struct is still fullscreen, at the same interval");
    params.Windowed = TRUE;
    params.FullScreen_RefreshRateInHz = 0;
    HookReset(device, &params);
    Pump();
    DestroyWindow(window);
}

} // namespace

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetThreadDesktop(CreateDesktopW(L"OptiScalerX86BridgeTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr));
    for (void*& slot : resetTable)
        slot = reinterpret_cast<void*>(FakeReset);
    Parameters();
    return failures;
}
