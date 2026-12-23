// The 64-bit host of the 32-bit bridge on a stage in memory: a game that changes its back buffer's format at the same
// size. On the software adapter (WARP), on a desktop of its own.
// tools\test-x86-bridge.cmd runs it.
#define wmain HostMain
#include "../tools/dx9-x86/host.cpp"
#undef wmain

int main()
{
    SetThreadDesktop(CreateDesktopW(L"OptiScalerX86HostTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr));
    Host& host = *new Host;
    host.window =
        CreateWindowW(L"STATIC", L"", WS_POPUP | WS_VISIBLE, 0, 0, 320, 200, nullptr, nullptr, nullptr, nullptr);
    const HWND child =
        CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 320, 200, host.window, nullptr, nullptr, nullptr);
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &host.device, nullptr, &host.context)) ||
        FAILED(host.device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetParent(IID_PPV_ARGS(&host.factory))))
        return 2;
    int failures = 0;
    uint64_t generation = 0;
    const std::pair<DXGI_FORMAT, const char*> formats[] { { DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8" },
                                                          { DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8" },
                                                          { DXGI_FORMAT_R10G10B10A2_UNORM, "RGB10A2" },
                                                          { DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8 again" } };
    for (const auto& [format, name] : formats)
    {
        dx9wire::Build request;
        request.generation = ++generation;
        request.window = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(child));
        request.width = 320;
        request.height = 200;
        request.format = format;
        request.pitch = 320 * 4;
        request.transport = Transport::SharedMemory;
        request.handle = reinterpret_cast<uintptr_t>(
            CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 320 * 200 * 4, nullptr));
        const Result result = host.Build(request);
        DXGI_SWAP_CHAIN_DESC1 desc {};
        if (host.swap)
            host.swap->GetDesc1(&desc);
        const bool ok = result == Result::Ready && desc.Format == format;
        std::printf("%s a %s back buffer: the host's swap chain is format %u\n", ok ? "PASS" : "FAIL", name,
                    unsigned(desc.Format));
        failures += !ok;
    }
    return failures;
}
