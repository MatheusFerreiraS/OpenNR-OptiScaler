#pragma once

// OpenFG at 4X and up under the game's DLSS-FG: OptiScaler presents and paces the generated frames itself.
//
// Streamline's DLSS-FG (sl.dlss_g) presents 2X and 3X fine on this route, but from 4 presents per real frame its
// present thread waits ~200 ms inside Present every real frame (FASE9, FASE10-PACING). With the pacer the game still
// asks Streamline for N (its menu), Streamline is told 1 (2X: one Evaluate per real frame with all the inputs, the
// path that works) and:
// - Evaluate generates all N frames at once into textures of the pacer (a set per real frame, three sets);
// - the swapchain Streamline presents to is the pacer (installed under Streamline at swapchain creation): it hands
//   out buffers of its own, drops Streamline's generated present, keeps a copy of the real one and returns at once;
// - a thread of the pacer presents the N generated frames and then the real one to OptiScaler's own swapchain wrapper,
//   one present at a time, spaced on the CPU over the real frame interval, no GPU waits ahead of a present.
// The real frame is never held: Streamline's calls return at once, and when frames come faster than they are
// shown the waits are skipped (catch-up) instead of dropping or slowing anything. Below 4X (or with the game's
// DLSS-FG off) every present goes straight through, as before, with one copy from the pacer's buffer.
// Installed only with OpenFGMaxGenerated >= 3 and OpenFGOwnPacing on: by default nothing changes.

#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdint>

namespace OpenFG
{

// Puts the pacer between Streamline and `inner` (OptiScaler's wrapper of the real swapchain) when the ini asks for it
// on this route. Returns what the caller gets as its swapchain: the pacer, or `inner` unchanged.
IDXGISwapChain1* WrapWithPacer(IDXGISwapChain1* inner, IUnknown* queue);

// A pacer is installed (Evaluate may hand frames to it)
bool PacerInstalled();

// The game asked Streamline's DLSS-FG for `frames` generated frames per real one: what goes to Streamline instead
// (1 while the pacer takes over, else `frames`). 0 = FG off.
uint32_t PacerForwardFrames(uint32_t frames);

// Generated frames per real one the pacer is making now (0: not in charge)
uint32_t PacerOwnFrames();

// Evaluate side. BeginFrame: textures for `count` generated frames of this real frame (backbuffer desc `bb`), in
// D3D12_RESOURCE_STATE_UNORDERED_ACCESS; false: not now (the frame goes Streamline's way). EndFrame after the
// generation was recorded on the list Streamline runs before its next present (generated = 0: nothing written).
struct PacerFrame
{
    uint32_t set = 0;
    uint32_t count = 0;
    ID3D12Resource* outputs[5] {};
};

bool PacerBeginFrame(ID3D12Device* device, const D3D12_RESOURCE_DESC& bb, uint32_t count, PacerFrame& frame);
void PacerEndFrame(const PacerFrame& frame, uint32_t generated);

// True on the pacer's own present thread (LocalPresent leaves the 3X drop-instead-of-wait path to Streamline's presents)
bool PacerPresenting();

} // namespace OpenFG
