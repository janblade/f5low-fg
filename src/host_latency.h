// How long the generator held the game's frames before it started on them, for the host's input latency line (f5lowPresentToGenerationMs).
// Written by the presenter thread, read by any thread. No Windows or D3D here: tests/host_latency_test.cpp builds it alone.
#pragma once
#include <atomic>

namespace hostlatency
{
// No frame went into generation for this long: the number is old (frame generation off, a pause, a loading screen)
inline constexpr double kStaleMs = 500.0;

class PresentToGeneration
{
public:
    // One frame that goes into generation. All times in clock ticks: the game's Present call, when the generator took the frame (the
    // presenter, or with GenBlock the generation thread), when the
    // game's GPU work of that frame was done. It starts at the later of the last two. A negative length is dropped (a bad stamp).
    void Note(long long arrive, long long pick, long long ready, long long ticksPerSecond)
    {
        const long long start = pick > ready ? pick : ready;
        if (arrive <= 0 || start < arrive || ticksPerSecond <= 0)
            return;
        const double ms = static_cast<double>(start - arrive) * 1000.0 / static_cast<double>(ticksPerSecond);
        const double before = Get(start, ticksPerSecond);
        ms_.store(before < 0.0 ? ms : before + (ms - before) / 8.0, std::memory_order_relaxed);
        at_.store(start, std::memory_order_release);
    }

    // The smoothed time in ms, -1 when there is none (no frame yet, or the last one is older than kStaleMs)
    double Get(long long now, long long ticksPerSecond) const
    {
        const long long at = at_.load(std::memory_order_acquire);
        if (at == 0 || ticksPerSecond <= 0 || static_cast<double>(now - at) * 1000.0 / static_cast<double>(ticksPerSecond) > kStaleMs)
            return -1.0;
        return ms_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<double> ms_ { 0.0 };
    std::atomic<long long> at_ { 0 }; // 0: nothing yet
};

inline PresentToGeneration g_presentToGeneration;
} // namespace hostlatency
