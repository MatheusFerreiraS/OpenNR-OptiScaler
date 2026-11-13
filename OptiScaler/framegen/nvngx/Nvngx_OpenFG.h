#pragma once
#include "IFGNvngx.h"
#include <d3d12.h>

// OpenFgRuntime.dll as the DLSS-FG provider: Streamline's DLSS-FG presents and paces, calling Evaluate once per
// generated frame (DLSSG.MultiFrameIndex k of DLSSG.MultiFrameCount N). The first call of a real frame records the
// inputs and makes all N frames, frame 1 straight into its output and the others into textures of ours, which the
// later calls copy out.
struct Nvngx_OpenFG_Handle
{
    unsigned int Id = 0;
    ID3D12Device* device = nullptr;
    uint32_t realFrames = 0;
    uint32_t count = 0;    // generated frames of the current real frame, 0 when nothing was made
    ID3D12Resource* extra[4] {}; // frames 2..N
    uint64_t extraWidth = 0;
    uint32_t extraHeight = 0;
    DXGI_FORMAT extraFormat = DXGI_FORMAT_UNKNOWN;
    ID3D12Resource* lastBackbuffer = nullptr; // index without DLSSG.MultiFrameIndex
    uint32_t lastIndex = 0;
    uint32_t evals = 0;
    uint32_t loggedShape = 0;
    bool warnedShape = false;
    float clipToPrevClip[16] {}; // the game's Streamline constants of this real frame
    float prevClipToClip[16] {};
};

class Nvngx_OpenFG : public IFGNvngx
{
  private:
    std::atomic_uint32_t lastIdCreated = 0;

  public:
    bool isDx12Available() override final;
    bool isVulkanAvailable() override final { return false; };

    NVSDK_NGX_Result D3D12_Init(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                ID3D12Device* InDevice, const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo,
                                NVSDK_NGX_Version InSDKVersion) override
    {
        return NVSDK_NGX_Result_Success;
    }

    NVSDK_NGX_Result D3D12_Init_Ext(unsigned long long InApplicationId, const wchar_t* InApplicationDataPath,
                                    ID3D12Device* InDevice, NVSDK_NGX_Version InSDKVersion,
                                    const NVSDK_NGX_FeatureCommonInfo* InFeatureInfo) override
    {
        return NVSDK_NGX_Result_Success;
    }

    NVSDK_NGX_Result D3D12_Shutdown() override { return NVSDK_NGX_Result_Success; }
    NVSDK_NGX_Result D3D12_Shutdown1(ID3D12Device* InDevice) override { return NVSDK_NGX_Result_Success; }

    NVSDK_NGX_Result D3D12_GetScratchBufferSize(NVSDK_NGX_Feature InFeatureId, const NVSDK_NGX_Parameter* InParameters,
                                                size_t* OutSizeInBytes) override;

    NVSDK_NGX_Result D3D12_CreateFeature(ID3D12GraphicsCommandList* InCmdList, NVSDK_NGX_Feature InFeatureID,
                                         NVSDK_NGX_Parameter* InParameters, NVSDK_NGX_Handle** OutHandle) override;

    NVSDK_NGX_Result D3D12_ReleaseFeature(NVSDK_NGX_Handle* InHandle) override;

    NVSDK_NGX_Result D3D12_GetFeatureRequirements(IDXGIAdapter* Adapter,
                                                  const NVSDK_NGX_FeatureDiscoveryInfo* FeatureDiscoveryInfo,
                                                  NVSDK_NGX_FeatureRequirement* OutSupported) override;

    NVSDK_NGX_Result D3D12_EvaluateFeature(ID3D12GraphicsCommandList* InCmdList,
                                           const NVSDK_NGX_Handle* InFeatureHandle, NVSDK_NGX_Parameter* InParameters,
                                           PFN_NVSDK_NGX_ProgressCallback InCallback) override;

    NVSDK_NGX_Result D3D12_PopulateParameters_Impl(NVSDK_NGX_Parameter* InParameters) override;

    int getMaxFakeFramesCount() override;
    FGNvngxReplacement getType() override { return FGNvngxReplacement::OpenFG; }
};
