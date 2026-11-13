#include "pch.h"
#include "Nvngx_OpenFG.h"

#include <NVNGX_Parameter.h>
#include <framegen/openfg/OpenFG_Bridge.h>
#include <misc/DeferredRelease.h>

// As Streamline's DLSS-FG hands them over (the other replacements read them the same way)
constexpr auto BackbufferState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr auto InputState = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr auto OutputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto ExtraState = D3D12_RESOURCE_STATE_COPY_SOURCE;

static void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, D3D12_RESOURCE_STATES dstState,
                 ID3D12Resource* src, D3D12_RESOURCE_STATES srcState)
{
    D3D12_RESOURCE_BARRIER barriers[2] {};
    UINT n = 0;

    auto add = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
    {
        if (from == to)
            return;

        barriers[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barriers[n].Transition.pResource = r;
        barriers[n].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barriers[n].Transition.StateBefore = from;
        barriers[n].Transition.StateAfter = to;
        ++n;
    };

    add(dst, dstState, D3D12_RESOURCE_STATE_COPY_DEST);
    add(src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE);

    if (n > 0)
        list->ResourceBarrier(n, barriers);

    list->CopyResource(dst, src);

    for (UINT i = 0; i < n; ++i)
        std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);

    if (n > 0)
        list->ResourceBarrier(n, barriers);
}

static void ReleaseExtra(Nvngx_OpenFG_Handle* h)
{
    for (auto& r : h->extra)
        DeferredRelease::Release(r);

    h->extraWidth = 0;
}

// Frames 2..count live in textures like the output until their own Evaluate copies them out
static bool EnsureExtra(Nvngx_OpenFG_Handle* h, ID3D12Resource* output, uint32_t count)
{
    auto desc = output->GetDesc();

    if (h->extraWidth != desc.Width || h->extraHeight != desc.Height || h->extraFormat != desc.Format)
        ReleaseExtra(h);

    desc.MipLevels = 1;
    desc.DepthOrArraySize = 1;
    desc.SampleDesc = { 1, 0 };
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

    for (uint32_t i = 0; i + 1 < count; ++i)
    {
        if (h->extra[i] != nullptr)
            continue;

        if (h->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, ExtraState, nullptr,
                                               IID_PPV_ARGS(&h->extra[i])) != S_OK)
        {
            LOG_ERROR("OpenFG: could not make the texture for generated frame {}", i + 2);
            return false;
        }

        h->extra[i]->SetName(L"OpenFG generated frame");
    }

    h->extraWidth = desc.Width;
    h->extraHeight = desc.Height;
    h->extraFormat = desc.Format;
    return true;
}

bool Nvngx_OpenFG::isDx12Available()
{
    std::error_code ec;
    return std::filesystem::exists(Util::DllPath().parent_path() / L"OpenFgRuntime.dll", ec);
}

int Nvngx_OpenFG::getMaxFakeFramesCount() { return (int) OpenFG::MaxGenerated; }

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId,
                                                          const NVSDK_NGX_Parameter* InParameters,
                                                          size_t* OutSizeInBytes)
{
    if (!OutSizeInBytes)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    *OutSizeInBytes = 0;
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                                   NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle)
{
    if (!OutHandle || !InCmdList)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    if (InFeatureID != NVSDK_NGX_Feature_FrameGeneration)
        return NVSDK_NGX_Result_FAIL_FeatureNotSupported;

    ID3D12Device* device = nullptr;

    if (InCmdList->GetDevice(IID_PPV_ARGS(&device)) != S_OK)
        return NVSDK_NGX_Result_FAIL_PlatformError;

    auto* handle = new Nvngx_OpenFG_Handle();
    handle->Id = lastIdCreated++;
    handle->device = device;
    *OutHandle = (NVSDK_NGX_Handle*) handle;

    LOG_INFO("OpenFG: DLSS-FG feature created, Streamline presents");
    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle)
{
    auto* handle = (Nvngx_OpenFG_Handle*) InHandle;

    if (!handle)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    ReleaseExtra(handle);
    handle->device->Release();
    delete handle;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                            const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                            NVSDK_NGX_FeatureRequirement* OutSupported)
{
    if (!OutSupported)
        return NVSDK_NGX_Result_Fail;

    OutSupported->FeatureSupported = NVSDK_NGX_FeatureSupportResult_Supported;
    OutSupported->MinHWArchitecture = 0x0;
    strcpy_s(OutSupported->MinOSVersion, "10.0.0");

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                                     const NVSDK_NGX_Handle* InFeatureHandle,
                                                     NVSDK_NGX_Parameter* InParameters,
                                                     PFN_NVSDK_NGX_ProgressCallback InCallback)
{
    auto* h = (Nvngx_OpenFG_Handle*) InFeatureHandle;

    if (!h || !InParameters || !InCmdList)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    uint32_t index = 1;
    uint32_t count = 1;
    InParameters->Get("DLSSG.MultiFrameIndex", &index);
    InParameters->Get("DLSSG.MultiFrameCount", &count);
    count = std::clamp<uint32_t>(count, 1, OpenFG::MaxGenerated);
    index = std::clamp<uint32_t>(index, 1, count);

    ID3D12Resource* backbuffer = nullptr;
    ID3D12Resource* output = nullptr;
    InParameters->Get("DLSSG.Backbuffer", &backbuffer);
    InParameters->Get("DLSSG.OutputInterpolated", &output);

    if (!backbuffer || !output)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    // First call of a real frame: inputs, then every generated frame of it
    if (index == 1)
    {
        h->count = 0;

        OpenFG::FrameInputs in {};
        InParameters->Get("DLSSG.Depth", &in.depth);
        InParameters->Get("DLSSG.MVecs", &in.motionVectors);
        InParameters->Get("DLSSG.HUDLess", &in.hudless);
        InParameters->Get("DLSSG.UI", &in.ui);
        in.depthState = in.motionVectorsState = in.hudlessState = in.uiState = InputState;
        InParameters->Get("DLSSG.DepthSubrectWidth", &in.renderWidth);
        InParameters->Get("DLSSG.DepthSubrectHeight", &in.renderHeight);
        InParameters->Get("DLSSG.MvecScaleX", &in.mvScale[0]);
        InParameters->Get("DLSSG.MvecScaleY", &in.mvScale[1]);

        void* clipToPrevClip = nullptr;
        void* prevClipToClip = nullptr;
        InParameters->Get("DLSSG.ClipToPrevClip", &clipToPrevClip);
        InParameters->Get("DLSSG.PrevClipToClip", &prevClipToClip);
        in.clipToPrevClip = (const float*) clipToPrevClip;
        in.prevClipToClip = (const float*) prevClipToClip;

        uint32_t depthInverted = 0;
        uint32_t reset = 0;
        InParameters->Get("DLSSG.DepthInverted", &depthInverted);
        InParameters->Get("DLSSG.Reset", &reset);
        in.invertedDepth = depthInverted != 0;
        in.reset = reset != 0 && !Config::Instance()->FGSkipReset.value_or_default();

        const auto bbDesc = backbuffer->GetDesc();
        const uint32_t slot = h->realFrames++; // the bridge wraps it to its slots

        if (in.depth && in.motionVectors && (count == 1 || EnsureExtra(h, output, count)) &&
            OpenFG::RecordInputs(h->device, InCmdList, slot, (uint32_t) bbDesc.Width, bbDesc.Height, bbDesc.Format,
                                 in))
        {
            ID3D12Resource* outputs[OpenFG::MaxGenerated] { output };
            D3D12_RESOURCE_STATES states[OpenFG::MaxGenerated] { OutputState };

            for (uint32_t i = 1; i < count; ++i)
            {
                outputs[i] = h->extra[i - 1];
                states[i] = ExtraState;
            }

            if (OpenFG::Generate(InCmdList, slot, backbuffer, BackbufferState, outputs, states, count))
                h->count = count;
        }

        ID3D12Resource* outputReal = nullptr;
        InParameters->Get("DLSSG.OutputReal", &outputReal);

        if (outputReal)
            Copy(InCmdList, outputReal, OutputState, backbuffer, BackbufferState);
    }
    else if (index <= h->count)
    {
        Copy(InCmdList, output, OutputState, h->extra[index - 2], ExtraState);
    }

    // Nothing made for this one: the real frame again rather than an old or empty texture
    if (index > h->count)
        Copy(InCmdList, output, OutputState, backbuffer, BackbufferState);

    return NVSDK_NGX_Result_Success;
}

static NVSDK_NGX_Result GetCurrentSettingsCallback(Nvngx_OpenFG_Handle* InHandle, NVSDK_NGX_Parameter* InParameters)
{
    if (!InHandle || !InParameters)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    InParameters->Set("DLSSG.MustCallEval", 1);
    InParameters->Set("DLSSG.BurstCaptureRunning", 0);

    return NVSDK_NGX_Result_Success;
}

static NVSDK_NGX_Result EstimateVRAMCallback(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
                                             uint32_t, uint32_t, size_t* EstimatedSize)
{
    if (EstimatedSize)
        *EstimatedSize = 300 * 1024 * 1024;

    return NVSDK_NGX_Result_Success;
}

NVSDK_NGX_Result Nvngx_OpenFG::D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters)
{
    if (!InParameters)
        return NVSDK_NGX_Result_FAIL_InvalidParameter;

    InParameters->Set("DLSSG.GetCurrentSettingsCallback", &GetCurrentSettingsCallback);
    InParameters->Set("DLSSG.EstimateVRAMCallback", &EstimateVRAMCallback);
    InParameters->Set("DLSSG.MultiFrameCountMax", (int) OpenFG::MaxGenerated);

    return NVSDK_NGX_Result_Success;
}
