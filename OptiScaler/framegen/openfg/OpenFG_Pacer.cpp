#include "pch.h"
#include "OpenFG_Pacer.h"

#ifndef OPENFG_PACER_STANDALONE
#include <State.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace OpenFG
{
namespace
{

using Clock = std::chrono::steady_clock;

constexpr uint32_t Sets = 3;     // real frames in flight: one being generated, one being presented, one spare
constexpr uint32_t Lists = 16;   // command allocators in the ring
constexpr uint32_t MaxGen = 5;
constexpr uint64_t MaxCopiesAhead = 2; // copies into the swapchain not yet done on the GPU before the next one waits

thread_local bool t_presenting = false;
std::atomic<bool> s_installed { false };
std::atomic<uint32_t> s_gameFrames { 0 };

double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

// A high resolution timer a millisecond at a time, then a spin
void WaitUntil(Clock::time_point t)
{
    static thread_local HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    for (;;)
    {
        const double left = Ms(t - Clock::now());

        if (left <= 0.0)
            return;

        if (left > 0.6 && timer != nullptr)
        {
            LARGE_INTEGER due { .QuadPart = -static_cast<LONGLONG>(std::min(left - 0.5, 1.0) * 10000.0) };

            if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
            {
                WaitForSingleObject(timer, 50);
                continue;
            }
        }

        YieldProcessor();
    }
}

// Plain format of the same layout (the runtime writes typed UAVs; a copy to the swapchain only needs the family)
DXGI_FORMAT PlainFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return f;
    }
}

struct Job
{
    uint32_t set = 0;
    uint32_t generated = 0;
    Clock::time_point start {}; // Streamline's generated present of this real frame came
    double interval = 0.0;      // real frame interval then (ms)
    UINT sync = 0;
    UINT flags = 0;
    bool hasReal = false; // the real frame is in the set's copy
    bool noReal = false;  // it will not come (Streamline went straight through)
};

class Pacer;
std::shared_mutex s_pacerMutex;
Pacer* s_pacer = nullptr;

class Pacer final : public IDXGISwapChain4
{
  public:
    Pacer(IDXGISwapChain1* inner, ID3D12CommandQueue* queue) : _inner(inner), _queue(queue)
    {
        _inner->AddRef();
        _queue->AddRef();
        _inner->QueryInterface(IID_PPV_ARGS(&_inner3));
        _inner->QueryInterface(IID_PPV_ARGS(&_inner4));
        _queue->GetDevice(IID_PPV_ARGS(&_device));

        _device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fence));
        _event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        for (auto& a : _allocators)
            _device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));

        _device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _allocators[0], nullptr, IID_PPV_ARGS(&_list));
        _list->Close();

        CreateBuffers();
        _thread = std::thread([this] { Run(); });

        LOG_INFO("OpenFG pacer: on the swapchain ({} buffers {}x{} format {}), Streamline presents to it",
                 (UINT) _buffers.size(), _desc.Width, _desc.Height, (UINT) _desc.Format);
    }

    ~Pacer()
    {
        {
            std::unique_lock lock(_jobMutex);
            _stop = true;
        }

        _jobCv.notify_all();

        if (_thread.joinable())
            _thread.join();

        WaitIdle();
        ReleaseBuffers();

        for (auto& s : _staging)
            if (s)
                s->Release();

        for (auto& set : _gens)
            for (auto& g : set)
                if (g)
                    g->Release();

        for (auto& a : _allocators)
            if (a)
                a->Release();

        if (_list)
            _list->Release();
        if (_fence)
            _fence->Release();
        if (_event)
            CloseHandle(_event);
        if (_device)
            _device->Release();
        if (_inner3)
            _inner3->Release();
        if (_inner4)
            _inner4->Release();

        _queue->Release();
        _inner->Release();
    }

    // ---- Evaluate side ----------------------------------------------------------------------------------------

    bool Begin(ID3D12Device* device, const D3D12_RESOURCE_DESC& bb, uint32_t count, PacerFrame& frame)
    {
        std::unique_lock lock(_jobMutex);
        const uint32_t s = _nextSet;

        // the set's last real frame still being presented: only when presenting fell far behind
        if (!_jobCv.wait_for(lock, std::chrono::milliseconds(30), [&] { return !_setBusy[s] || _stop; }) || _stop)
        {
            ++_stats.busy;
            return false;
        }

        const DXGI_FORMAT format = PlainFormat(bb.Format);

        if (!SameFamily(format, _desc.Format) || bb.Width != _desc.Width || bb.Height != _desc.Height)
        {
            if (!_toldMismatch)
            {
                _toldMismatch = true;
                LOG_WARN("OpenFG pacer: backbuffer {}x{} format {} does not copy to the swapchain ({}x{} format {}), "
                         "Streamline presents",
                         bb.Width, bb.Height, (UINT) bb.Format, _desc.Width, _desc.Height, (UINT) _desc.Format);
            }

            return false;
        }

        if (format != _genFormat || _genCount < count)
        {
            // new textures: the old ones may still be read by copies on the GPU
            for (uint32_t i = 0; i < Sets; ++i)
                if (_setBusy[i])
                {
                    ++_stats.busy;
                    return false;
                }

            WaitIdle();

            for (auto& set : _gens)
                for (auto& g : set)
                    if (g)
                        g->Release(), g = nullptr;

            D3D12_RESOURCE_DESC d {};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = _desc.Width;
            d.Height = _desc.Height;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = format;
            d.SampleDesc = { 1, 0 };
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

            for (uint32_t i = 0; i < Sets; ++i)
                for (uint32_t k = 0; k < count; ++k)
                    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                               IID_PPV_ARGS(&_gens[i][k]))))
                    {
                        LOG_ERROR("OpenFG pacer: can't create the generated frame textures");
                        _genCount = 0;
                        return false;
                    }

            _genFormat = format;
            _genCount = count;
        }

        // the copies out of this set done on the GPU before the next real frame writes it
        if (_fence->GetCompletedValue() < _setFence[s] && !WaitFence(_setFence[s], 30))
        {
            ++_stats.busy;
            return false;
        }

        _setBusy[s] = true;
        _nextSet = (s + 1) % Sets;
        frame.set = s;
        frame.count = count;

        for (uint32_t k = 0; k < MaxGen; ++k)
            frame.outputs[k] = k < count ? _gens[s][k] : nullptr;

        return true;
    }

    void End(const PacerFrame& frame, uint32_t generated)
    {
        std::unique_lock lock(_jobMutex);

        if (generated == 0)
        {
            // nothing made: Streamline presents this real frame its own way
            _setBusy[frame.set] = false;
            _jobCv.notify_all();
            return;
        }

        _ready = true;
        _readySet = frame.set;
        _readyGenerated = generated;
        _readyTime = Clock::now();
        _readyThread = GetCurrentThreadId();
    }

    // ---- IUnknown ---------------------------------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
    {
        if (ppv == nullptr)
            return E_POINTER;

        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
            riid == __uuidof(IDXGISwapChain) || riid == __uuidof(IDXGISwapChain1) ||
            (riid == __uuidof(IDXGISwapChain2) && _inner3) || (riid == __uuidof(IDXGISwapChain3) && _inner3) ||
            (riid == __uuidof(IDXGISwapChain4) && _inner4))
        {
            AddRef();
            *ppv = static_cast<IDXGISwapChain4*>(this);
            return S_OK;
        }

        // OptiScaler's wrapper identity and anything else: the swapchain below
        return _inner->QueryInterface(riid, ppv);
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++_refs; }

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --_refs;

        if (left == 0)
        {
            {
                std::unique_lock lock(s_pacerMutex);

                if (s_pacer == this)
                {
                    s_pacer = nullptr;
                    s_installed = false;
                }
            }

            LOG_INFO("OpenFG pacer: swapchain released");
            delete this;
        }

        return left;
    }

    // ---- IDXGIObject / IDXGIDeviceSubObject -------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override { return _inner->SetPrivateData(n, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override { return _inner->SetPrivateDataInterface(n, u); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override { return _inner->GetPrivateData(n, s, d); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID r, void** p) override { return _inner->GetParent(r, p); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID r, void** p) override { return _inner->GetDevice(r, p); }

    // ---- IDXGISwapChain ---------------------------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override { return OnPresent(sync, flags, nullptr); }

    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID riid, void** surface) override
    {
        std::unique_lock lock(_callMutex);

        if (index >= _buffers.size() || _buffers[index] == nullptr)
            return DXGI_ERROR_INVALID_CALL;

        return _buffers[index]->QueryInterface(riid, surface);
    }

    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fs, IDXGIOutput* target) override
    {
        std::unique_lock lock(_callMutex);
        Drain();
        return _inner->SetFullscreenState(fs, target);
    }

    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* fs, IDXGIOutput** target) override { return _inner->GetFullscreenState(fs, target); }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override { return _inner->GetDesc(d); }

    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT w, UINT h, DXGI_FORMAT f, UINT flags) override
    {
        return Resize([&] { return _inner->ResizeBuffers(count, w, h, f, flags); });
    }

    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* p) override { return _inner->ResizeTarget(p); }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** o) override { return _inner->GetContainingOutput(o); }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override { return _inner->GetFrameStatistics(s); }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* c) override { return _inner->GetLastPresentCount(c); }

    // ---- IDXGISwapChain1 --------------------------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* d) override { return _inner->GetDesc1(d); }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* d) override { return _inner->GetFullscreenDesc(d); }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* h) override { return _inner->GetHwnd(h); }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID r, void** u) override { return _inner->GetCoreWindow(r, u); }

    HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p) override
    {
        return OnPresent(sync, flags, p);
    }

    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return _inner->IsTemporaryMonoSupported(); }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** o) override { return _inner->GetRestrictToOutput(o); }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA* c) override { return _inner->SetBackgroundColor(c); }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA* c) override { return _inner->GetBackgroundColor(c); }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION r) override { return _inner->SetRotation(r); }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION* r) override { return _inner->GetRotation(r); }

    // ---- IDXGISwapChain2 / 3 / 4 ------------------------------------------------------------------------------

    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT w, UINT h) override { return _inner3->SetSourceSize(w, h); }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* w, UINT* h) override { return _inner3->GetSourceSize(w, h); }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT l) override { return _inner3->SetMaximumFrameLatency(l); }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* l) override { return _inner3->GetMaximumFrameLatency(l); }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return _inner3->GetFrameLatencyWaitableObject(); }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F* m) override { return _inner3->SetMatrixTransform(m); }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F* m) override { return _inner3->GetMatrixTransform(m); }

    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return _index; }

    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE c, UINT* s) override
    {
        return _inner3->CheckColorSpaceSupport(c, s);
    }

    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE c) override { return _inner3->SetColorSpace1(c); }

    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT count, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT* mask,
                                             IUnknown* const* queues) override
    {
        return Resize(
            [&]
            {
                const HRESULT hr = _inner3->ResizeBuffers1(count, w, h, f, flags, mask, queues);

                ID3D12CommandQueue* q = nullptr;
                if (hr == S_OK && queues != nullptr && queues[0] != nullptr &&
                    queues[0]->QueryInterface(IID_PPV_ARGS(&q)) == S_OK)
                {
                    // the presents go to this queue now: the copies before them too
                    WaitIdle();
                    _queue->Release();
                    _queue = q;
                }

                return hr;
            });
    }

    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE t, UINT s, void* m) override
    {
        return _inner4 ? _inner4->SetHDRMetaData(t, s, m) : E_NOINTERFACE;
    }

  private:
    // ---- Streamline's presents ----------------------------------------------------------------------------------

    HRESULT OnPresent(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
    {
        if (flags & DXGI_PRESENT_TEST)
            return params ? _inner->Present1(sync, flags, params) : _inner->Present(sync, flags);

        std::unique_lock call(_callMutex);
        const auto now = Clock::now();
        const uint32_t current = _index;
        _index = (_index + 1) % (uint32_t) _buffers.size();

        std::unique_lock lock(_jobMutex);

        if (_ready)
        {
            // Streamline's generated present of a real frame Evaluate made frames for: ours take its place, from now
            _ready = false;

            if (_lastStart.time_since_epoch().count() != 0)
            {
                const double dt = Ms(now - _lastStart);
                _interval = dt > 0.0 && dt < 150.0 ? (_interval > 0.0 ? _interval * 0.9 + dt * 0.1 : dt) : 0.0;
            }

            _lastStart = now;

            Job job;
            job.set = _readySet;
            job.generated = _readyGenerated;
            job.start = now;
            job.interval = _interval;
            job.sync = sync;
            job.flags = flags & ~DXGI_PRESENT_DO_NOT_WAIT;
            _jobs.push_back(job);
            _waitingReal = true;
            ++_stats.real;
            // Evaluate and this present come one after the other on Streamline's present thread; the real present
            // about half a frame later (the trace says otherwise when Streamline orders them differently)
            Trace("generated present of Streamline dropped, set {} ({} frames), {:.2f} ms after Evaluate, thread {} "
                  "(Evaluate on {})",
                  job.set, job.generated, Ms(now - _readyTime), GetCurrentThreadId(), _readyThread);
            lock.unlock();
            _jobCv.notify_all();
            return S_OK;
        }

        if (_waitingReal)
        {
            // the real frame: copied out of the buffer Streamline wrote (it reuses it) and presented by the thread
            _waitingReal = false;
            Job* job = _jobs.empty() ? nullptr : &_jobs.back();

            if (job != nullptr && !job->hasReal && !job->noReal)
            {
                const uint32_t set = job->set;
                lock.unlock();
                const bool copied = Capture(_buffers[current], set);
                lock.lock();

                // the job is still the last one (only this thread adds jobs)
                if (copied)
                    _jobs.back().hasReal = true;
                else
                    _jobs.back().noReal = true;

                Trace("real present of Streamline taken, set {}, {:.2f} ms after its generated one", set,
                      Ms(now - _lastStart));
                lock.unlock();
                _jobCv.notify_all();
                return S_OK;
            }
        }

        // straight through, on this thread, after whatever the pacer still has to present
        if (!_jobs.empty() && !_jobs.back().hasReal)
            _jobs.back().noReal = true;

        _jobCv.notify_all();
        const bool drained =
            _jobCv.wait_for(lock, std::chrono::milliseconds(250), [&] { return _jobs.empty() && !_busyPresenting; });
        ++_stats.through;
        lock.unlock();

        if (!drained)
            LOG_WARN("OpenFG pacer: own presents still running after 250 ms, presenting Streamline's frame anyway");

        return CopyAndPresent(_buffers[current], D3D12_RESOURCE_STATE_PRESENT, sync, flags, params);
    }

    // ---- the pacer's thread -----------------------------------------------------------------------------------

    void Run()
    {
        SetThreadDescription(GetCurrentThread(), L"OpenFG pacer");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        std::unique_lock lock(_jobMutex);

        while (!_stop)
        {
            _jobCv.wait(lock, [&] { return _stop || !_jobs.empty(); });

            if (_stop)
                break;

            Job job = _jobs.front();
            _busyPresenting = true;

            // spacing: the generated frames and the real one evenly over a little less than the real frame interval
            // from the moment Streamline handed the frame over; none when the next real frame is already waiting
            const double span = job.interval * 0.95;
            const double step = job.generated > 0 ? span / (job.generated + 1) : 0.0;

            for (uint32_t k = 0; k < job.generated && !_stop; ++k)
            {
                const auto target = job.start + std::chrono::duration_cast<Clock::duration>(
                                                    std::chrono::duration<double, std::milli>(step * k));
                const bool behind = _jobs.size() > 1;
                lock.unlock();

                if (behind)
                    ++_stats.catchUp;
                else
                    WaitUntil(target);

                Track(target);
                CopyAndPresent(_gens[job.set][k], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, job.sync, job.flags, nullptr);
                ++_stats.generated;
                lock.lock();
            }

            // the real frame: Streamline hands it over about half a frame after the generated one
            const auto realTarget = job.start + std::chrono::duration_cast<Clock::duration>(
                                                    std::chrono::duration<double, std::milli>(step * job.generated));
            const auto giveUp = job.start + std::chrono::milliseconds(job.interval > 0.0 ? 100 : 50);
            _jobCv.wait_until(lock, giveUp, [&] { return _stop || _jobs.front().hasReal || _jobs.front().noReal; });

            if (!_stop && _jobs.front().hasReal)
            {
                const bool behind = _jobs.size() > 1;
                lock.unlock();

                if (behind)
                    ++_stats.catchUp;
                else
                    WaitUntil(realTarget);

                Track(realTarget);
                CopyAndPresent(_staging[job.set], D3D12_RESOURCE_STATE_COMMON, job.sync, job.flags, nullptr);
                ++_stats.shownReal;
                lock.lock();
            }
            else if (!_stop)
            {
                ++_stats.lostReal;
            }

            _setFence[job.set] = _fenceValue;
            _setBusy[job.set] = false;
            _jobs.pop_front();
            _busyPresenting = false;
            lock.unlock();
            _jobCv.notify_all();
            Report();
            lock.lock();
        }
    }

    // how late a present went out against its spot (the HUD's frame time evenness)
    void Track(Clock::time_point target)
    {
        const double late = Ms(Clock::now() - target);
        _stats.lateSum += std::max(late, 0.0);
        _stats.lateMax = std::max(_stats.lateMax, late);
        ++_stats.lateCount;
    }

    // ---- GPU work -------------------------------------------------------------------------------------------

    ID3D12GraphicsCommandList* BeginList()
    {
        const uint32_t a = _nextAllocator;
        _nextAllocator = (_nextAllocator + 1) % Lists;

        if (_fence->GetCompletedValue() < _allocatorFence[a])
            WaitFence(_allocatorFence[a], 1000);

        _allocators[a]->Reset();
        _list->Reset(_allocators[a], nullptr);
        _currentAllocator = a;
        return _list;
    }

    void Submit()
    {
        _list->Close();
        ID3D12CommandList* l = _list;
        _queue->ExecuteCommandLists(1, &l);
        _queue->Signal(_fence, ++_fenceValue);
        _allocatorFence[_currentAllocator] = _fenceValue;
    }

    static void Copy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, D3D12_RESOURCE_STATES dstState,
                     ID3D12Resource* src, D3D12_RESOURCE_STATES srcState)
    {
        D3D12_RESOURCE_BARRIER b[2] {};
        b[0].Transition = { dst, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, dstState, D3D12_RESOURCE_STATE_COPY_DEST };
        b[1].Transition = { src, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE };
        list->ResourceBarrier(2, b);
        list->CopyResource(dst, src);
        std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
        std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
        list->ResourceBarrier(2, b);
    }

    // Streamline's real frame out of the buffer it wrote, on the swapchain's queue right after it handed it over
    bool Capture(ID3D12Resource* buffer, uint32_t set)
    {
        std::unique_lock gpu(_gpuMutex);

        if (_staging[set] == nullptr)
        {
            auto d = buffer->GetDesc();
            d.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

            if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON,
                                                        nullptr, IID_PPV_ARGS(&_staging[set]))))
            {
                LOG_ERROR("OpenFG pacer: can't create the real frame copy");
                return false;
            }
        }

        Copy(BeginList(), _staging[set], D3D12_RESOURCE_STATE_COMMON, buffer, D3D12_RESOURCE_STATE_PRESENT);
        Submit();
        return true;
    }

    // One present: the frame copied into the swapchain's current buffer, then OptiScaler's wrapper presents it (its
    // overlay, Anti-Lag 2 markers, the real Present). The only wait is on the CPU, when copies pile up on the GPU.
    HRESULT CopyAndPresent(ID3D12Resource* src, D3D12_RESOURCE_STATES srcState, UINT sync, UINT flags,
                           const DXGI_PRESENT_PARAMETERS* params)
    {
        {
            std::unique_lock gpu(_gpuMutex);

            if (_fenceValue > MaxCopiesAhead && _fence->GetCompletedValue() < _fenceValue - MaxCopiesAhead)
            {
                const auto t = Clock::now();
                WaitFence(_fenceValue - MaxCopiesAhead, 100);
                _stats.gpuWaitMs += Ms(Clock::now() - t);
            }

            const UINT index = _inner3 ? _inner3->GetCurrentBackBufferIndex() : 0;

            if (index < _real.size() && _real[index] != nullptr && src != nullptr)
            {
                Copy(BeginList(), _real[index], D3D12_RESOURCE_STATE_PRESENT, src, srcState);
                Submit();
            }
        }

        const auto t = Clock::now();
        t_presenting = true;
        const HRESULT hr = params ? _inner->Present1(sync, flags, params) : _inner->Present(sync, flags);
        t_presenting = false;
        const double ms = Ms(Clock::now() - t);
        _stats.presentMax = std::max(_stats.presentMax, ms);
        ++_stats.presents;

        if (ms > 30.0 && _slowLogged++ < 20)
            LOG_WARN("OpenFG pacer: Present took {:.1f} ms (flags {:X})", ms, flags);

        if (hr != S_OK && hr != DXGI_STATUS_OCCLUDED && _errorsLogged++ < 10)
            LOG_WARN("OpenFG pacer: Present returned {:X}", (UINT) hr);

        return hr;
    }

    bool WaitFence(uint64_t value, DWORD ms)
    {
        if (_fence->GetCompletedValue() >= value)
            return true;

        // its own event: called from the pacer thread and from Streamline's
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        _fence->SetEventOnCompletion(value, e);
        WaitForSingleObject(e, ms);
        CloseHandle(e);
        return _fence->GetCompletedValue() >= value;
    }

    void WaitIdle()
    {
        if (_fence && _fenceValue > 0)
            WaitFence(_fenceValue, 2000);
    }

    // Waits for the pacer's thread to present what it has (Streamline's frame going straight through next, a resize)
    void Drain()
    {
        std::unique_lock lock(_jobMutex);

        if (!_jobs.empty() && !_jobs.back().hasReal)
            _jobs.back().noReal = true;

        _jobCv.notify_all();
        _jobCv.wait_for(lock, std::chrono::milliseconds(500), [&] { return _jobs.empty() && !_busyPresenting; });
    }

    template <typename F> HRESULT Resize(F&& resize)
    {
        std::unique_lock call(_callMutex);
        Drain();
        WaitIdle();
        ReleaseBuffers();

        {
            std::unique_lock lock(_jobMutex);
            std::unique_lock gpu(_gpuMutex);

            for (auto& s : _staging)
                if (s)
                    s->Release(), s = nullptr;

            if (_ready)
                _setBusy[_readySet] = false;

            _ready = _waitingReal = false;
        }

        const HRESULT hr = resize();
        CreateBuffers();
        LOG_INFO("OpenFG pacer: swapchain resized ({:X}), {} buffers {}x{} format {}", (UINT) hr,
                 (UINT) _buffers.size(), _desc.Width, _desc.Height, (UINT) _desc.Format);
        return hr;
    }

    // The buffers Streamline writes (ours, same description as the real ones) and the real ones the copies go to
    void CreateBuffers()
    {
        _inner->GetDesc1(&_desc);
        _index = 0;

        for (UINT i = 0; i < _desc.BufferCount; ++i)
        {
            ID3D12Resource* real = nullptr;
            _inner->GetBuffer(i, IID_PPV_ARGS(&real));
            _real.push_back(real);

            ID3D12Resource* mine = nullptr;

            if (real != nullptr)
            {
                auto d = real->GetDesc();
                d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                D3D12_HEAP_PROPERTIES heap { D3D12_HEAP_TYPE_DEFAULT };

                if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                                            D3D12_RESOURCE_STATE_PRESENT, nullptr,
                                                            IID_PPV_ARGS(&mine))))
                    LOG_ERROR("OpenFG pacer: can't create buffer {}", i);
                else
                    mine->SetName(std::format(L"OpenFG pacer buffer {}", i).c_str());
            }

            _buffers.push_back(mine);
        }

        if (_buffers.empty())
            _buffers.push_back(nullptr);
    }

    void ReleaseBuffers()
    {
        for (auto* b : _buffers)
            if (b)
                b->Release();

        for (auto* b : _real)
            if (b)
                b->Release();

        _buffers.clear();
        _real.clear();
    }

    static bool SameFamily(DXGI_FORMAT a, DXGI_FORMAT b) { return PlainFormat(a) == PlainFormat(b); }

    template <typename... Args> void Trace(std::format_string<Args...> fmt, Args&&... args)
    {
        if (_traced < 24)
        {
            ++_traced;
            LOG_INFO("OpenFG pacer: {}", std::format(fmt, std::forward<Args>(args)...));
        }
    }

    void Report()
    {
        const auto now = Clock::now();

        if (_stats.since.time_since_epoch().count() == 0)
            _stats.since = now;

        const double secs = std::chrono::duration<double>(now - _stats.since).count();

        if (secs < 5.0)
            return;

        if (_stats.presents > 0 || _stats.through > 0)
            LOG_INFO("OpenFG pacer: last {:.1f} s: {:.0f} presents/s ({:.0f} real/s, {} generated, {} real shown, {} real "
                     "lost), {} straight through, {} catch-up, late avg {:.2f} ms max {:.1f}, Present max {:.1f} ms, GPU "
                     "wait {:.1f} ms, set busy {}, interval {:.2f} ms",
                     secs, _stats.presents / secs, _stats.real / secs, _stats.generated, _stats.shownReal,
                     _stats.lostReal, _stats.through, _stats.catchUp,
                     _stats.lateCount ? _stats.lateSum / _stats.lateCount : 0.0, _stats.lateMax, _stats.presentMax,
                     _stats.gpuWaitMs, _stats.busy, _interval);

        _stats = {};
        _stats.since = now;
    }

    IDXGISwapChain1* _inner = nullptr;
    IDXGISwapChain3* _inner3 = nullptr;
    IDXGISwapChain4* _inner4 = nullptr;
    ID3D12CommandQueue* _queue = nullptr;
    ID3D12Device* _device = nullptr;
    std::atomic<ULONG> _refs { 1 };

    DXGI_SWAP_CHAIN_DESC1 _desc {};
    std::vector<ID3D12Resource*> _buffers; // Streamline writes these
    std::vector<ID3D12Resource*> _real;    // the swapchain's own
    uint32_t _index = 0;

    ID3D12Fence* _fence = nullptr;
    uint64_t _fenceValue = 0;
    HANDLE _event = nullptr;
    ID3D12CommandAllocator* _allocators[Lists] {};
    uint64_t _allocatorFence[Lists] {};
    uint32_t _nextAllocator = 0;
    uint32_t _currentAllocator = 0;
    ID3D12GraphicsCommandList* _list = nullptr;

    ID3D12Resource* _gens[Sets][MaxGen] {};
    ID3D12Resource* _staging[Sets] {};
    DXGI_FORMAT _genFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t _genCount = 0;
    uint64_t _setFence[Sets] {};
    bool _setBusy[Sets] {};
    uint32_t _nextSet = 0;
    bool _toldMismatch = false;

    // Evaluate -> the next present
    bool _ready = false;
    uint32_t _readySet = 0;
    uint32_t _readyGenerated = 0;
    Clock::time_point _readyTime {};
    DWORD _readyThread = 0;
    bool _waitingReal = false;
    Clock::time_point _lastStart {};
    double _interval = 0.0;

    std::mutex _callMutex; // Streamline's calls
    std::mutex _gpuMutex;  // the command list ring
    std::mutex _jobMutex;  // jobs, sets, Evaluate handover
    std::condition_variable _jobCv;
    std::deque<Job> _jobs;
    bool _busyPresenting = false;
    bool _stop = false;
    std::thread _thread;

    struct Stats
    {
        Clock::time_point since {};
        uint32_t presents = 0, generated = 0, real = 0, shownReal = 0, lostReal = 0, through = 0, catchUp = 0, busy = 0;
        uint32_t lateCount = 0;
        double lateSum = 0.0, lateMax = 0.0, presentMax = 0.0, gpuWaitMs = 0.0;
    } _stats;

    uint32_t _traced = 0;
    uint32_t _slowLogged = 0;
    uint32_t _errorsLogged = 0;
};

} // namespace

IDXGISwapChain1* WrapWithPacer(IDXGISwapChain1* inner, IUnknown* queueUnknown)
{
    if (inner == nullptr || queueUnknown == nullptr)
        return inner;

#ifndef OPENFG_PACER_STANDALONE
    const auto& state = State::Instance();
    auto* config = Config::Instance();

    if (state.activeFgNvngx != FGNvngxReplacement::OpenFG || !config->OpenFGOwnPacing.value_or_default() ||
        config->OpenFGMaxGenerated.value_or_default() < 3)
        return inner;
#endif

    ID3D12CommandQueue* queue = nullptr;

    if (queueUnknown->QueryInterface(IID_PPV_ARGS(&queue)) != S_OK)
        return inner;

    IDXGISwapChain3* inner3 = nullptr;

    if (inner->QueryInterface(IID_PPV_ARGS(&inner3)) != S_OK)
    {
        queue->Release();
        return inner;
    }

    inner3->Release();
    auto* pacer = new Pacer(inner, queue);
    queue->Release();

    // the caller's reference moves to the pacer (it holds its own on `inner`)
    inner->Release();

    {
        std::unique_lock lock(s_pacerMutex);
        s_pacer = pacer;
        s_installed = true;
    }

    return pacer;
}

bool PacerInstalled() { return s_installed.load(); }

uint32_t PacerForwardFrames(uint32_t frames)
{
    if (!s_installed.load())
        return frames;

    const uint32_t before = s_gameFrames.exchange(frames);

    if (before != frames)
        LOG_INFO("OpenFG pacer: the game asks for {} generated frames per real one, {}", frames,
                 frames >= 3 ? "OptiScaler presents them (Streamline is told 1)" : "Streamline presents");

    return frames >= 3 ? 1 : frames;
}

uint32_t PacerOwnFrames()
{
    const uint32_t frames = s_gameFrames.load();
    return s_installed.load() && frames >= 3 ? std::min(frames, MaxGen) : 0;
}

bool PacerBeginFrame(ID3D12Device* device, const D3D12_RESOURCE_DESC& bb, uint32_t count, PacerFrame& frame)
{
    std::shared_lock lock(s_pacerMutex);

    if (s_pacer == nullptr || count == 0 || count > MaxGen)
        return false;

    return s_pacer->Begin(device, bb, count, frame);
}

void PacerEndFrame(const PacerFrame& frame, uint32_t generated)
{
    std::shared_lock lock(s_pacerMutex);

    if (s_pacer != nullptr)
        s_pacer->End(frame, generated);
}

bool PacerPresenting() { return t_presenting; }

} // namespace OpenFG
