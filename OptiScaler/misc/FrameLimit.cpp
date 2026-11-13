#include "pch.h"
#include "FrameLimit.h"

#include "Config.h"
#include "State.h"
#include <framegen/IFGFeature.h>
// #include "hooks/D3D11Hooks.h"

// https://learn.microsoft.com/en-us/windows/win32/sync/using-waitable-timer-objects
inline int FrameLimit::timer_sleep(int64_t hundred_ns)
{
    static HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due_time;

    due_time.QuadPart = -hundred_ns;

    if (!timer)
        return 1;

    if (!SetWaitableTimerEx(timer, &due_time, 0, NULL, NULL, NULL, 0))
        return 2;

    if (WaitForSingleObject(timer, 1000) != WAIT_OBJECT_0)
        return 3;

    return 0;
};

inline int FrameLimit::busywait_sleep(int64_t ns)
{
    auto current_time = Util::GetTimestamp();
    auto wait_until = current_time + ns;
    while (current_time < wait_until)
    {
        current_time = Util::GetTimestamp();
    }
    return 0;
}

inline int FrameLimit::combined_sleep(int64_t ns)
{
    constexpr int64_t busywait_threshold = 2'000'000; // 2ms
    int status {};
    auto current_time = Util::GetTimestamp();
    if (ns <= busywait_threshold)
        status = busywait_sleep(ns);
    else
        status = timer_sleep((ns - busywait_threshold) / 100);

    if (int64_t sleep_deviation = ns - (Util::GetTimestamp() - current_time); sleep_deviation > 0 && !status)
        status = busywait_sleep(sleep_deviation);

    return status;
}

float FrameLimit::targetFps()
{
    auto& state = State::Instance();
    auto fpsLimit = Config::Instance()->FramerateLimit.value_or_default();

    if (auto fg = state.currentFG; fg != nullptr && fg->IsActive() && !fg->IsPaused() &&
                                   state.activeFgOutput == FGOutput::XeFG && state.xefgDynamicCapFps > 0.0f &&
                                   (fpsLimit <= 0.0f || state.xefgDynamicCapFps < fpsLimit))
    {
        return state.xefgDynamicCapFps;
    }

    // OpenFG as the game's DLSS-FG at 3X and up: Streamline presents every frame itself, and with more presented
    // frames than the display shows the presents wait on the swapchain and its pacing stalls ~200 ms per real frame
    // (Cyberpunk 4X, RX 9070 XT, with Anti-Lag 2 and with the FPS limiter alike). The presented rate is held just under
    // the refresh rate, as XeFG's Dynamic MFG target (116 at 120 Hz); the output divides it by the DLSSG count.
    if (state.activeFgNvngx == FGNvngxReplacement::OpenFG && state.dlssgDetectedInterpolationCount >= 2)
    {
        static int refresh = 0;
        static uint64_t checked = 0;
        const uint64_t now = Util::GetTimestamp();

        if (refresh <= 0 || now - checked > 2'000'000'000ull)
        {
            checked = now;
            // the window can be gone for a moment (0 Hz read while the game was minimised): the last rate stays
            const int r = Util::GetActiveRefreshRate(state.currentSwapchainDesc.OutputWindow);

            if (r > 0 && r != refresh)
            {
                LOG_INFO("OpenFG: display {} Hz, presented frames held under {:.0f} fps at 3X and up", r,
                         std::floor(r - r * r / 3600.0));
                refresh = r;
            }
        }

        if (refresh > 0)
        {
            const float cap = std::floor((float) refresh - (float) refresh * (float) refresh / 3600.0f);

            if (fpsLimit <= 0.0f || cap < fpsLimit)
                return cap;
        }
    }

    return fpsLimit;
}

void FrameLimit::sleep(bool fgActive)
{
    if (auto fpsCap = targetFps(); fpsCap != 0.0f)
    {
        uint64_t min_interval_us = std::clamp((uint64_t) (1'000'000 / fpsCap), 0ULL, 100'000'000ULL);

        // The limit counts presented frames, the real frames come once per batch
        if (fgActive)
        {
            auto fg = State::Instance().CurrentFG();
            min_interval_us *= fg != nullptr ? fg->GetInterpolatedFrameCount() + 1 : 2;
        }

        static uint64_t previous_frame_time = 0;
        uint64_t current_time = Util::GetTimestamp();
        uint64_t frame_time = current_time - previous_frame_time;
        if (frame_time < 1000 * min_interval_us)
        {
            if (auto res = combined_sleep(min_interval_us * 1000 - frame_time); res)
                LOG_ERROR("Sleep command failed: {}", res);
        }
        previous_frame_time = Util::GetTimestamp();
    }
}
