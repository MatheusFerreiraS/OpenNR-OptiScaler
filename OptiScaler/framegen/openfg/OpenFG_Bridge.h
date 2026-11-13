#pragma once

// OpenFG (OpenFgRuntime.dll, MIT, our DLSS-FG reimplementation) as a frame generator, two ways:
// - FGOutput=OpenFG with a game DLSS-FG input: Nvngx_OpenFG serves the game's Streamline DLSS-FG calls (the game's
//   own switch and multiplier, Streamline's pacing, up to 6X).
// - FGOutput=OpenFG with any other input: FSRFG_Dx12 runs (the FFX swapchain presents and paces, one generated frame
//   per real one) and its frame generation callback calls the runtime instead of the FFX dispatch.
// The runtime is loaded once from OptiScaler's folder (shaders in openfg\ beside it); its context is built in the
// background when the frame size is known and rebuilt on a size, format or preset change. Any failure: no generated
// frames (the game keeps running without FG).

#include <State.h>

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

// Generated frames per real one the runtime can make (6X)
constexpr uint32_t MaxGenerated = 5;

// OpenFG generates this session (either way)
bool Active();

// FGOutput=OpenFG with this input runs under the game's DLSS-FG (Streamline) as its provider
inline bool OnGameDlssg(FGInput input) { return input == FGInput::DLSSG || input == FGInput::NvngxFG; }

// On a list that runs while the game still owns the inputs: makes sure a context for this frame size exists (built
// in the background), then copies this frame's inputs into slot `slot`. False while not ready or after a failure.
bool RecordInputs(ID3D12Device* device, ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t width, uint32_t height,
                  DXGI_FORMAT format, const FrameInputs& in);

// Writes `count` generated frames between the previous real frame and this one. False: nothing written.
bool Generate(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* backbuffer,
              D3D12_RESOURCE_STATES backbufferState, ID3D12Resource* const* outputs,
              const D3D12_RESOURCE_STATES* outputStates, uint32_t count);

// One generated frame per call, as the game's DLSS-FG calls Evaluate: index 1 (after RecordInputs for `slot`) makes the
// real-frame half and frame 1, index k frame k of that real frame. True: the output was written (generated, or the
// backbuffer when the runtime has no real frame for it). False: nothing written.
bool GenerateIndexed(ID3D12GraphicsCommandList* list, uint32_t slot, uint32_t index, uint32_t count,
                     ID3D12Resource* backbuffer, D3D12_RESOURCE_STATES backbufferState, ID3D12Resource* output,
                     D3D12_RESOURCE_STATES outputState);

// One line for the menu / log: "running ...", "building ...", "off: <why>"
std::string Status();
// GPU time of the last frames (ms), zero when unknown; count = generated frames of the last real one
void Timings(float& realMs, float& generatedMs, uint32_t& count);

void Shutdown();

} // namespace OpenFG
