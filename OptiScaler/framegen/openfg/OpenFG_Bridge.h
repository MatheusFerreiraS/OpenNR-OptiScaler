#pragma once

// OpenFG (OpenFgRuntime.dll, MIT, our DLSS-FG reimplementation, FG Lite) as the generator behind the FSR FG output:
// FGOutput=OpenFG runs FSRFG_Dx12 (the FFX swapchain does presentation and pacing) and its frame generation callback
// calls the runtime instead of the FFX dispatch. The runtime is loaded once from OptiScaler's folder (shaders in
// openfg\ beside it); its context is built in the background when the swapchain size is known and rebuilt on a size
// or format change. Any failure: no generated frames (the game keeps running without FG).

#include <d3d12.h>

#include <cstdint>
#include <string>

namespace OpenFG
{

struct FrameInputs
{
    ID3D12Resource* depth = nullptr;
    D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* motionVectors = nullptr;
    D3D12_RESOURCE_STATES motionVectorsState = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* hudless = nullptr;
    D3D12_RESOURCE_STATES hudlessState = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* ui = nullptr;
    D3D12_RESOURCE_STATES uiState = D3D12_RESOURCE_STATE_COMMON;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    float mvScale[2] {}; // MV texel * mvScale = UV offset
    const float* clipToPrevClip = nullptr;
    const float* prevClipToClip = nullptr;
    bool invertedDepth = true;
    bool reset = false;
};

// FGOutput=OpenFG for this session
bool Active();

// From FSRFG_Dx12::Dispatch on its prepare list: makes sure a context for this swapchain exists (built in the
// background), then copies this frame's inputs into slot `slot`. False while not ready or after a failure.
bool RecordInputs(ID3D12Device* device, ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t width, uint32_t height,
                  DXGI_FORMAT format, const FrameInputs& in);

// From the FFX frame generation callback. Writes `count` generated frames. False: nothing written, the caller asks
// FFX for no generated frames.
bool Generate(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* backbuffer,
              D3D12_RESOURCE_STATES backbufferState, ID3D12Resource* const* outputs,
              const D3D12_RESOURCE_STATES* outputStates, uint32_t count);

// One line for the menu / log: "running ...", "building ...", "off: <why>"
std::string Status();
// GPU time of the last frames (ms), zero when unknown
void Timings(float& realMs, float& generatedMs);

void Shutdown();

} // namespace OpenFG
