// OpenSR through OptiScaler's NGX entry points, as a game asks for DLSS Super Resolution: OptiScaler.dll is loaded from
// this folder, the D3D12 device is made on the AMD adapter, a SuperSampling feature is created with the kit's sizes and
// flags (HDR, render-size motion vectors, reversed Z) and evaluated on the OpenSR kit's raw frames. The output frames go
// to <out dir>, for a byte compare with OpenSrRuntime.dll driven alone (OpenSR tools/sr_rt.py).
//
//   opensr_ngx_smoke.exe <kit dir> <rw> <rh> <ow> <oh> <frames> <jitter file> <out dir> [--flags N] [--subrect W H]
//
// --flags replaces the create flags (LDR or display-size motion vectors must fall back to FSR); --subrect renders a
// smaller part of the frame each evaluate, as dynamic resolution does.
//
// The folder holds OptiScaler.dll, OptiScaler.ini ([OpenSR] Enabled=true, sharpening and output scaling off),
// OpenSrRuntime.dll and opensr\ (kernels and an nvngx_dlss*.dll). Exit code 0 when every frame ran through OpenSR.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

static void check(HRESULT hr, const char* w)
{
    if (FAILED(hr))
    {
        char b[128];
        snprintf(b, sizeof b, "%s failed 0x%08lx", w, (unsigned long) hr);
        throw std::runtime_error(b);
    }
}

static void ngx(NVSDK_NGX_Result r, const char* w)
{
    if (NVSDK_NGX_FAILED(r))
    {
        char b[128];
        snprintf(b, sizeof b, "%s failed 0x%08x", w, (unsigned) r);
        throw std::runtime_error(b);
    }
}

static std::vector<uint8_t> read_file(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    if (!f)
        throw std::runtime_error("cannot open " + p);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), {});
}

static D3D12_RESOURCE_BARRIER tr(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER x {};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
    return x;
}

int main(int argc, char** argv)
{
    if (argc < 9)
    {
        fprintf(stderr, "usage: opensr_ngx_smoke <kit dir> <rw> <rh> <ow> <oh> <frames> <jitter file> <out dir>\n");
        return 2;
    }

    try
    {
        const std::string kit = argv[1], outdir = argv[8];
        const uint32_t rw = atoi(argv[2]), rh = atoi(argv[3]), ow = atoi(argv[4]), oh = atoi(argv[5]);
        const int nf = atoi(argv[6]);
        int flags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                    NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
        uint32_t sw = rw, sh = rh;
        for (int i = 9; i < argc; ++i)
        {
            if (!strcmp(argv[i], "--flags") && i + 1 < argc)
                flags = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--subrect") && i + 2 < argc)
                sw = atoi(argv[i + 1]), sh = atoi(argv[i + 2]), i += 2;
        }
        std::vector<float> jit;
        {
            std::ifstream jf(argv[7]);
            float a, b;
            while (jf >> a >> b)
                jit.push_back(a), jit.push_back(b);
        }
        if (int(jit.size()) < 2 * nf)
            throw std::runtime_error("jitter file has fewer frames");

        HMODULE opti = LoadLibraryW(L"OptiScaler.dll");
        if (!opti)
            throw std::runtime_error("OptiScaler.dll did not load");
        auto init = (decltype(&NVSDK_NGX_D3D12_Init)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Init");
        auto alloc = (decltype(&NVSDK_NGX_D3D12_AllocateParameters)) GetProcAddress(opti, "NVSDK_NGX_D3D12_AllocateParameters");
        auto create = (decltype(&NVSDK_NGX_D3D12_CreateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_CreateFeature");
        auto evaluate = (decltype(&NVSDK_NGX_D3D12_EvaluateFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_EvaluateFeature");
        auto release = (decltype(&NVSDK_NGX_D3D12_ReleaseFeature)) GetProcAddress(opti, "NVSDK_NGX_D3D12_ReleaseFeature");
        auto shutdown = (decltype(&NVSDK_NGX_D3D12_Shutdown1)) GetProcAddress(opti, "NVSDK_NGX_D3D12_Shutdown1");
        if (!init || !alloc || !create || !evaluate || !release || !shutdown)
            throw std::runtime_error("OptiScaler.dll lacks the NGX D3D12 exports");

        IDXGIFactory6* f = nullptr;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)), "CreateDXGIFactory2");
        IDXGIAdapter1* ad = nullptr;
        for (UINT i = 0; f->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) == S_OK; ++i)
        {
            DXGI_ADAPTER_DESC1 d;
            ad->GetDesc1(&d);
            if (d.VendorId == 0x1002)
                break;
            ad->Release(), ad = nullptr;
        }
        if (!ad)
            throw std::runtime_error("no AMD adapter");
        ID3D12Device* dev = nullptr;
        check(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev)), "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
        ID3D12CommandQueue* q = nullptr;
        check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)), "queue");
        ID3D12CommandAllocator* ca = nullptr;
        check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca)), "alloc");
        ID3D12GraphicsCommandList* cl = nullptr;
        check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, nullptr, IID_PPV_ARGS(&cl)), "list");
        ID3D12Fence* fence = nullptr;
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        uint64_t fv = 0;
        auto submit = [&]
        {
            check(cl->Close(), "close");
            ID3D12CommandList* l = cl;
            q->ExecuteCommandLists(1, &l);
            check(q->Signal(fence, ++fv), "signal");
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(fv, ev);
            WaitForSingleObject(ev, 30000);
            CloseHandle(ev);
            check(dev->GetDeviceRemovedReason(), "device removed");
            check(ca->Reset(), "alloc reset");
            check(cl->Reset(ca, nullptr), "list reset");
        };

        auto tex = [&](uint32_t w, uint32_t h, DXGI_FORMAT fmt, D3D12_RESOURCE_STATES st)
        {
            D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, fmt, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
            ID3D12Resource* r = nullptr;
            check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "texture");
            return r;
        };
        auto buf = [&](uint64_t size, D3D12_HEAP_TYPE t, D3D12_RESOURCE_STATES st)
        {
            D3D12_HEAP_PROPERTIES hp { t };
            D3D12_RESOURCE_DESC rd { D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
            ID3D12Resource* r = nullptr;
            check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)), "buffer");
            return r;
        };

        const auto SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        ID3D12Resource* color = tex(rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT, SRV);
        ID3D12Resource* depth = tex(rw, rh, DXGI_FORMAT_R32_FLOAT, SRV);
        ID3D12Resource* mv = tex(rw, rh, DXGI_FORMAT_R16G16_FLOAT, SRV);
        ID3D12Resource* expo = tex(1, 1, DXGI_FORMAT_R32_FLOAT, SRV);
        ID3D12Resource* out = tex(ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, UAV);
        const uint64_t cp = (uint64_t(rw) * 8 + 255) & ~255ull, dp = (uint64_t(rw) * 4 + 255) & ~255ull;
        const uint64_t o_c = 0, o_d = o_c + cp * rh, o_m = (o_d + dp * rh + 511) & ~511ull, o_e = (o_m + dp * rh + 511) & ~511ull;
        ID3D12Resource* up = buf(o_e + 512, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        const uint32_t opitch = (ow * 8 + 255) & ~255u;
        ID3D12Resource* rb = buf(uint64_t(opitch) * oh, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

        auto upload = [&](uint64_t off, ID3D12Resource* t, const std::vector<uint8_t>& data, uint32_t w, uint32_t h, uint32_t bpp)
        {
            const uint32_t pitch = (w * bpp + 255) & ~255u;
            uint8_t* m = nullptr;
            check(up->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map");
            for (uint32_t y = 0; y < h; ++y)
                memcpy(m + off + uint64_t(y) * pitch, data.data() + uint64_t(y) * w * bpp, size_t(w) * bpp);
            up->Unmap(0, nullptr);
            D3D12_RESOURCE_BARRIER b = tr(t, SRV, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->ResourceBarrier(1, &b);
            D3D12_RESOURCE_DESC rd = t->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
            dev->GetCopyableFootprints(&rd, 0, 1, off, &fp, nullptr, nullptr, nullptr);
            fp.Footprint.RowPitch = pitch;
            D3D12_TEXTURE_COPY_LOCATION from { up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            from.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION to { t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
        };

        ngx(init(0x5e5e, L".", dev, nullptr, NVSDK_NGX_Version_API), "NVSDK_NGX_D3D12_Init");
        NVSDK_NGX_Parameter* p = nullptr;
        ngx(alloc(&p), "AllocateParameters");
        p->Set(NVSDK_NGX_Parameter_Width, rw);
        p->Set(NVSDK_NGX_Parameter_Height, rh);
        p->Set(NVSDK_NGX_Parameter_OutWidth, ow);
        p->Set(NVSDK_NGX_Parameter_OutHeight, oh);
        p->Set(NVSDK_NGX_Parameter_PerfQualityValue, (int) NVSDK_NGX_PerfQuality_Value_MaxQuality);
        p->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        NVSDK_NGX_Handle* handle = nullptr;
        ngx(create(cl, NVSDK_NGX_Feature_SuperSampling, p, &handle), "CreateFeature");
        submit();
        printf("feature created\n");

        for (int fi = 0; fi < nf; ++fi)
        {
            char n[32];
            snprintf(n, sizeof n, "%04d.raw", fi);
            upload(o_c, color, read_file(kit + "/color/" + n), rw, rh, 8);
            upload(o_d, depth, read_file(kit + "/depth/" + n), rw, rh, 4);
            upload(o_m, mv, read_file(kit + "/motion_vectors/" + n), rw, rh, 4);
            upload(o_e, expo, read_file(kit + "/exposure/" + n), 1, 1, 4);

            p->Set(NVSDK_NGX_Parameter_Color, color);
            p->Set(NVSDK_NGX_Parameter_Depth, depth);
            p->Set(NVSDK_NGX_Parameter_MotionVectors, mv);
            p->Set(NVSDK_NGX_Parameter_ExposureTexture, expo);
            p->Set(NVSDK_NGX_Parameter_Output, out);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, jit[2 * fi]);
            p->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, jit[2 * fi + 1]);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
            p->Set(NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
            p->Set(NVSDK_NGX_Parameter_Reset, fi == 0 ? 1 : 0);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, sw);
            p->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, sh);
            p->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
            p->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);
            p->Set(NVSDK_NGX_Parameter_Sharpness, 0.0f);
            ngx(evaluate(cl, handle, p, nullptr), "EvaluateFeature");

            D3D12_RESOURCE_BARRIER b = tr(out, UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
            cl->ResourceBarrier(1, &b);
            D3D12_RESOURCE_DESC rd = out->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp {};
            dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
            D3D12_TEXTURE_COPY_LOCATION to { rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
            to.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION from { out, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
            cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            cl->ResourceBarrier(1, &b);
            submit();

            uint8_t* m = nullptr;
            check(rb->Map(0, nullptr, reinterpret_cast<void**>(&m)), "map rb");
            snprintf(n, sizeof n, "/f%04d.rgba16f", fi);
            std::ofstream o(outdir + n, std::ios::binary);
            for (uint32_t y = 0; y < oh; ++y)
                o.write(reinterpret_cast<const char*>(m + uint64_t(y) * opitch), std::streamsize(ow) * 8);
            rb->Unmap(0, nullptr);
        }

        ngx(release(handle), "ReleaseFeature");
        shutdown(dev);
        printf("ok, %d frames\n", nf);
        return 0;
    }
    catch (const std::exception& e)
    {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
