// sink.h - a swap chain a XeSS-FG library presents INTO, and our pacer in front of the real chain: the present-sink shape of
// docs/GENERATORS.md. Used by the dlssg generator (generators/dlssg.h); the intel generator will reuse it.
//
// Intel's libxess_fg presents a burst back to back from a worker thread of its own: the generated frames and the application's
// frame, 6 Present calls within a millisecond or two at 6x, then nothing until the next application frame. The sink takes those
// Present calls and lets them out on the real swap chain one spacing apart.
//
//   library -> SinkFactory::CreateSwapChainForHwnd -> a REAL chain exactly as the application asked for it
//   library -> SinkSwapChain (what the library sees as its swap chain)
//       GetCurrentBackBufferIndex: counts the frames taken, modulo the application's buffer count (the library hands this index on to the
//         application's own GetBuffer, so it must stay below that count - an index up to 11 crashed the application's GetBuffer)
//       GetBuffer(any index): the staging texture of the next frame (one of kSlots, same description as the real chain's buffers) - the
//         library asks for it right before each Present, so every frame of a burst gets a texture of its own
//       stable buffers (SinkFactory(real, true); DLSS-G through Streamline): the library takes its buffers once and then draws into
//         buffer[GetCurrentBackBufferIndex()], so GetBuffer(i) is always staging texture i; its Present returns once the next index's
//         texture is out of the queue and copied (what a real chain guarantees), so it never draws over a frame not yet shown
//       Present: queues the frame (sync, flags) and returns; blocks only while the queue is full
//       everything else: forwarded to the real chain
//   pacer thread: for each queued frame, a spacing after the last one: copy the staging texture into the real chain's current back
//       buffer (on the chain's queue, behind the library's work for it), then the real Present
//
// The spacing: the library's frames come in bursts of SetBurst() frames (generated + application); the time between burst starts is
// smoothed (1/8, one 1.5x hitch ignored at a time, three in a row off by 1.3x = a new pace) and divided by the burst size. With a burst
// of 1 (frame generation off) every frame goes out as it arrives. A burst starts when a frame comes a while after the library's last
// Present returned (not by counting frames): a game in a menu stops tagging and the library then presents one frame per application
// frame with frame generation still on (Cyberpunk); such short bursts go out as they arrive too and do not steer the pace.
//
// Schedule mode (Generator=intel or dlssg, F5LOW_SINK_PACE=schedule): instead of spacing a burst by its smoothed burst interval, the frames are
// released on the own generator's D3D12 schedule (pace_sched.h, pace_lead.h): the game side stamps every application Present
// (AppPresent), the stamps give the smoothed interval and each batch's base; frame j of a batch (generated 1..n, then the real one) goes out
// at base + pacelead::Offset(lead, step, j + 1), the lead frozen per batch and raised by generated frames whose staging copy was still
// running at their time (the same "late" the own generator feeds it). A frame past its time is presented on arrival and followed no
// sooner than half a step (Bound). Without stamps (no game-side wrapper) or before enough are seen, the burst spacing below applies.
//
// What a stamp is (GPU stamps, SinkGpuStamps=1 default): the own generator bases its schedule on the moment each application frame was
// DONE ON THE GPU (xefg_own.h: appFence signalled on the application's queue behind the frame, a watcher thread takes the time its
// completion event fired). The CPU time of the game's Present carries the game thread's jitter (several ms in RDR2), the GPU time does
// not. The sink does the same: AppPresent signals a fence of its own on the APPLICATION'S queue (SinkFactory::SetStampQueue: the queue
// the host gave InitFromDesc, which is what the own generator's appFence is signalled on) so the signal lands behind the game's frame work
// submitted so far, and a watcher thread takes the time the GPU reached it. It is NOT the queue the library made its chain with: Intel
// presents on a present queue of its own (a Signal there would only say "Intel finished the frame before"); for DLSS-G the two are
// logged for every library when the chain is made ("sink: chain made on library queue ..."). No application queue, or one on another device than the sink's: no GPU
// stamps, the CPU time of the Present is used (counted). The Present call itself only does the (non-blocking) Signal. The pairing of a burst with an application Present stays by the CPU time of the Present (PickStampBy:
// a burst takes the newest Present not later than its first frame); the GPU time of that Present is the value the schedule is based on.
// The library may hand the sink its first generated frame before the GPU has finished the application's frame, so the GPU time is not
// there yet when the burst arrives: it is read when the pacer thread is about to release the batch's first frame (ResolveBatch), waiting
// for it at most two app frame intervals (the generated frame cannot be shown before the application's frame is done anyway). No GPU
// time then (no fence, device removed, the wait ran out): counted as a miss, and the base is drawn (NextBase, as always) towards the CPU
// time of that Present MOVED BY the smoothed GPU-minus-CPU offset of the GPU-stamped batches: the raw CPU time sits a GPU latency off the
// GPU stamps, and falling back to it made the base jump there and back, two hitches per miss. After a real pause it resets, as every base
// does. Before the first GPU stamp, after a reset, and after three misses in a row the CPU time is used as it is (pacesched::GpuBase). Precision: the time is the wake-up of
// a thread after the fence completed, so it trails the GPU's completion by the scheduler's latency (tens of microseconds to ~1 ms), and
// when the GPU is more than one frame behind the watcher takes several frames at the same wake-up (the stamps of the late ones are too
// late, never early); both are far below the CPU jitter this replaces.
//
// The lag (pacesched::Lag): the schedule runs behind the GPU timeline by as much as generated frames came out late lately, as the own
// generator's paceLag (xefg_own.h): raised at once to the most a frame was late (on top of the lag its batch was scheduled with), 0.98 per
// batch down, at most MaxLag app frames (f5low.ini MaxLag=, default 0.5; 0 = none). "Late" is the same as for the lead rule: only our own
// GPU wait counts. Lead and lag: the batch base is the GPU stamp + lag; frame j goes out at base + Offset(lead, step, j + 1). The lag moves
// the whole batch later, the lead moves it earlier by (step - lead). The own generator uses one OR the other (the lead on its D3D12 path,
// where each pass is recorded just before its present; the lag on its CUDA path, where the passes are done ahead and a lag only gives
// them time). The sink has both, but the lead goes first and the lag is the overflow: a late frame raises the lag only when the lead has
// no room, i.e. PaceLead is off or the batch's frozen lead was already at its cap (a step). Raising both for the same late frame
// overshot by 1-3 ms and added latency to the real frame. MaxLag=0 or PaceLead=off take either out for an A/B. The lag falls 2 % per
// batch as it arrives (Tensor: per app frame) and is reset with the schedule. The defaults (SinkGpuStamps on, this lag rule) are not
// game-tested yet: a game A/B is pending.
//
// Capture mode (include/f5low_capture.h; capture.h): a chain made while the host has a callback set hands every frame to it instead of
// showing it (EnqueueCapture, RunCapture). Nothing is paced, nothing reaches the real chain, and a staging texture is not handed to the
// library again before the host released it.
//
// Only what Intel's 1.3.4.95 uses is implemented with care (see the plan, Story 3 step 1); the rest is forwarded.
#pragma once
#include "scproxy.h"
#include "../sl_unwrap.h"
#include "../pace_lead.h"
#include "../pace_sched.h"
#include "release_rule.h"
#include "../wait_bound.h"
#include "capture.h"

#include <d3d12.h>

#include <chrono>
#include <condition_variable>
#include <deque>
#include <thread>

namespace xsink
{
inline LONGLONG Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

inline double Freq()
{
    static const double f = [] {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        return static_cast<double>(q.QuadPart);
    }();
    return f;
}

// A test-harness trace switch (SINK_TRACE, SINK_TRACE2): set in the environment.
inline bool EnvSet(const char* name)
{
    char v[8];
    return GetEnvironmentVariableA(name, v, sizeof(v)) != 0;
}

// High-resolution timer for all but the last ~1 ms, then a spin.
inline void WaitUntil(LONGLONG target)
{
    static thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;)
    {
        const double ms = static_cast<double>(target - Now()) * 1000.0 / Freq();
        if (ms <= 0)
            return;
        if (ms > 1.5 && timer)
        {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>((ms - 1.0) * 10000.0);
            SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 100);
        }
        else
            YieldProcessor();
    }
}

// Statistics (gaps between the real Presents, GPU time per staging copy, SINK_PROBE) are collected when the harness turned the proxies
// on (scproxy::g_enabled) or F5LOW_SINK_STATS=1 is set (g_stats: the DLL logs them when its context is destroyed). Off in a game.
inline bool g_stats = false;
inline bool Collect() { return scproxy::g_enabled || g_stats; }

inline std::vector<double> g_outGaps;       // ms between the real Present calls, over the whole run (survives the chain)
inline std::mutex g_outMu;
inline std::mutex g_linkMu;                 // the factory <-> sink link (SinkFactory::last, SinkSwapChain::owner)
inline std::vector<double> g_outTimes;      // QPC ms of each real Present call's return (XEFG_CUDA_PACELOG lists them; tests/pacer_ab.ps1)
inline std::vector<double> g_copyGpuMs;     // GPU ms of each staging copy (timestamps around it)
inline std::vector<std::pair<uint64_t, int>> g_probe;    // SINK_PROBE (harness): frame number, x of the first bright-yellow pixel in row 540 (-1 none)
// SINK_PROBE_DUMP=<file> (harness): row 540 of the first frames shown, to compare two runs pixel by pixel (written with the statistics):
// u32 rows, u32 bytes per row, then per row u64 frame number + the row bytes. At most kProbeRows rows.
inline constexpr size_t kProbeRows = 1500;
inline std::vector<std::pair<uint64_t, std::vector<uint8_t>>> g_probeRows;

// PaceMode and the per-frame release decision (paced or on arrival) live in release_rule.h (host-tested).
struct PaceCfg
{
    PaceMode mode = PaceMode::Burst;
    bool leadAuto = true;               // PaceLead: automatic, else leadFixedMs (0 = off)
    double leadFixedMs = 0;
    bool wideCap = false;               // test: the lead may reach a whole app frame minus one step (n steps), not one step
    double testLeadMs = 0;              // test: a fixed lead, not clamped to a step (at most two intervals)
    double maxLag = 0.5;                // MaxLag=: the schedule's lag at most, in app frames (pacesched::Lag); 0 = none
    bool gpuStamps = true;              // SinkGpuStamps=: stamp the application's frames when the GPU is done with them, not when the game calls Present
};
inline constexpr uint32_t kAutoMaxBurst = 2;    // Auto: the schedule only at 2x (A/B 2026-11-03: from 3x the first generated frame of a burst is late and gap sd/pm_sd are worse than the burst spacing)
inline void (*g_log)(const char* fmt, ...) = nullptr;
inline std::atomic<double> g_arrSum[8], g_arrMax[8];            // schedule mode: arrival after the app Present, per burst frame j
inline std::atomic<uint64_t> g_arrN[8], g_lateJ[8];
inline std::atomic<double> g_lateJSum[8];     // schedule mode: late generated frames per burst frame j, and how late (ms)

// Schedule mode statistics (the harness reads them with the sink's gaps)
inline std::atomic<uint64_t> g_schedBatches { 0 }, g_schedNoStamp { 0 }, g_schedFrames { 0 }, g_schedLate { 0 }, g_schedStamps { 0 };
inline std::atomic<uint64_t> g_schedGpu { 0 }, g_schedCpu { 0 }, g_schedGpuMiss { 0 };  // batches based on a GPU stamp / on the CPU time of the Present / of those, a GPU stamp was asked for but did not come in time
inline double g_leadMin = 1e9, g_leadMax = 0;       // under g_outMu: the frozen lead's range (ms)
inline double g_lagSum = 0, g_lagMax = 0;           // under g_outMu: the lag the batches were scheduled with (ms)
inline uint64_t g_lagN = 0;
inline double g_ageSum = 0, g_ageMax = 0;           // under g_outMu: how far the GPU stamp trails the CPU time of the same Present (ms)
inline uint64_t g_ageN = 0;
inline double g_ivCpu[2] = {}, g_ivGpu[2] = {};     // under g_outMu: sum and sum of squares of the app frame intervals, by CPU time and by GPU stamp (same batches)
inline uint64_t g_ivN = 0;

inline size_t g_depthStat = 0;              // the last sink's deepest queue and how often the library had to wait for room (set when it is released)
inline unsigned g_fullStat = 0;

inline void ResetGaps()
{
    std::lock_guard<std::mutex> l(g_outMu);
    g_outGaps.clear();
    g_outTimes.clear();
    g_copyGpuMs.clear();
    g_probe.clear();
    g_schedBatches = g_schedNoStamp = g_schedFrames = g_schedLate = g_schedStamps = 0;
    g_schedGpu = g_schedCpu = g_schedGpuMiss = 0;
    g_lagSum = g_lagMax = g_ageSum = g_ageMax = 0;
    g_lagN = g_ageN = g_ivN = 0;
    g_ivCpu[0] = g_ivCpu[1] = g_ivGpu[0] = g_ivGpu[1] = 0;
    for (int i = 0; i < 8; ++i)
    {
        g_arrSum[i] = 0;
        g_arrMax[i] = 0;
        g_arrN[i] = 0;
        g_lateJ[i] = 0;
        g_lateJSum[i] = 0;
    }
    g_leadMin = 1e9;
    g_leadMax = 0;
    g_probeRows.clear();
}

// The statistics as text lines: the harness prints them, the DLL logs them.
inline std::vector<std::string> StatsLines()
{
    std::vector<std::string> lines;
    char buf[512];
    std::lock_guard<std::mutex> l(g_outMu);
    snprintf(buf, sizeof(buf), "sink: deepest queue %zu, the library waited for room %u times", g_depthStat, g_fullStat);
    lines.push_back(buf);
    if (!scproxy::GapText(buf, sizeof(buf), "sink: gaps between the real chain's Present calls", g_outGaps).empty())
        lines.push_back(buf);
    if (!scproxy::GapText(buf, sizeof(buf), "sink: GPU time per staging copy (values, not gaps)", g_copyGpuMs).empty())
        lines.push_back(buf);
    if (EnvSet("XEFG_CUDA_PACELOG"))
        for (const double t : g_outTimes)
        {
            snprintf(buf, sizeof(buf), "sink: pace t=%.3f", t);
            lines.push_back(buf);
        }
    if (g_schedBatches || g_schedStamps)
    {
        snprintf(buf, sizeof(buf), "sink: schedule: %llu app Presents stamped, %llu batches (%llu without a stamp), lead %.1f..%.1f ms, %llu late generated frames of %llu",
                 static_cast<unsigned long long>(g_schedStamps.load()), static_cast<unsigned long long>(g_schedBatches.load()), static_cast<unsigned long long>(g_schedNoStamp.load()), g_leadMin, g_leadMax,
                 static_cast<unsigned long long>(g_schedLate.load()), static_cast<unsigned long long>(g_schedFrames.load()));
        lines.push_back(buf);
        snprintf(buf, sizeof(buf), "sink: schedule bases: %llu on a GPU stamp, %llu on the CPU time of the Present (%llu of those asked for a GPU stamp that did not come in time); lag %.2f mean, %.2f max ms over %llu batches",
                 static_cast<unsigned long long>(g_schedGpu.load()), static_cast<unsigned long long>(g_schedCpu.load()), static_cast<unsigned long long>(g_schedGpuMiss.load()),
                 g_lagN ? g_lagSum / static_cast<double>(g_lagN) : 0.0, g_lagMax, static_cast<unsigned long long>(g_lagN));
        lines.push_back(buf);
        if (g_ageN)
        {
            snprintf(buf, sizeof(buf), "sink: GPU stamp trails the CPU time of its Present by %.2f ms mean (%.2f max) over %llu batches", g_ageSum / static_cast<double>(g_ageN), g_ageMax,
                     static_cast<unsigned long long>(g_ageN));
            lines.push_back(buf);
        }
        if (g_ivN > 2)
        {
            const double n = static_cast<double>(g_ivN);
            const auto sd = [n](const double* s) { return std::sqrt((std::max)(0.0, s[1] / n - (s[0] / n) * (s[0] / n))); };
            snprintf(buf, sizeof(buf), "sink: app frame interval over %llu batches: mean %.3f ms, sd %.3f ms by the CPU time of the Present, sd %.3f ms by the GPU stamp",
                     static_cast<unsigned long long>(g_ivN), g_ivGpu[0] / n, sd(g_ivCpu), sd(g_ivGpu));
            lines.push_back(buf);
        }
    }
    if (g_schedLate)
    {
        std::string a = "sink: late generated frames per burst frame j (count, mean ms late):";
        for (int i = 0; i < 8 && g_arrN[i]; ++i)
        {
            snprintf(buf, sizeof(buf), "  j%d %llu (%.2f)", i, static_cast<unsigned long long>(g_lateJ[i].load()), g_lateJ[i] ? g_lateJSum[i].load() / static_cast<double>(g_lateJ[i].load()) : 0.0);
            a += buf;
        }
        lines.push_back(a);
    }
    if (g_arrN[0])
    {
        std::string a = "sink: arrival after the app Present, mean (max) ms per burst frame j:";
        for (int i = 0; i < 8 && g_arrN[i]; ++i)
        {
            snprintf(buf, sizeof(buf), "  j%d %.2f (%.2f)", i, g_arrSum[i].load() / static_cast<double>(g_arrN[i].load()), g_arrMax[i].load());
            a += buf;
        }
        lines.push_back(a);
    }
    if (g_probe.empty())
        return lines;
    if (char dumpPath[MAX_PATH]; !g_probeRows.empty() && GetEnvironmentVariableA("SINK_PROBE_DUMP", dumpPath, sizeof dumpPath))
    {
        std::sort(g_probeRows.begin(), g_probeRows.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        if (FILE* fp = nullptr; fopen_s(&fp, dumpPath, "wb") == 0 && fp)
        {
            const uint32_t rows = static_cast<uint32_t>(g_probeRows.size()), bytes = static_cast<uint32_t>(g_probeRows[0].second.size());
            fwrite(&rows, 4, 1, fp);
            fwrite(&bytes, 4, 1, fp);
            for (const auto& r : g_probeRows)
            {
                fwrite(&r.first, 8, 1, fp);
                fwrite(r.second.data(), 1, r.second.size(), fp);
            }
            fclose(fp);
            lines.push_back("sink probe: " + std::to_string(rows) + " rows of row 540 written to " + dumpPath);
        }
    }
    // The test pattern's bar moves the same distance each frame: the steps between shown frames say whether they are in order
    std::sort(g_probe.begin(), g_probe.end());
    std::map<int, unsigned> steps;
    unsigned none = 0;
    for (size_t i = 1; i < g_probe.size(); ++i)
    {
        if (g_probe[i].second < 0 || g_probe[i - 1].second < 0)
        {
            ++none;
            continue;
        }
        int d = g_probe[i].second - g_probe[i - 1].second;
        if (d < -960)
            d += 1920;      // the bar wrapped round
        ++steps[d];
    }
    std::string t = "sink probe: " + std::to_string(g_probe.size()) + " frames, " + std::to_string(none) + " without the bar; steps between shown frames (px: count):";
    for (const auto& [d, c] : steps)
        if (c * 200 >= g_probe.size())
            t += "  " + std::to_string(d) + ": " + std::to_string(c);
    t += "  (steps under 0.5% left out)";
    lines.push_back(t);
    if (EnvSet("SINK_PROBE_DUMP"))      // tests: the bar's x of every frame shown, in order (which k of a burst a deviation hits)
    {
        std::string seq = "sink probe x:";
        for (const auto& pr : g_probe)
            seq += " " + std::to_string(pr.second);
        lines.push_back(seq);
    }
    return lines;
}

inline void PrintStats(FILE* out)
{
    for (const std::string& t : StatsLines())
        fprintf(out, "%s\n", t.c_str());
}

class SinkSwapChain final : public scproxy::LogSwapChain
{
    struct Item
    {
        UINT sync, flags, slot;     // slot: the staging texture holding the frame
        // Schedule mode: its planned release (QPC) and the batch it belongs to
        bool sched = false;
        LONGLONG step = 0;
        uint64_t batch = 0;         // its Batch (seq): the base, set when the pacer reaches the batch's first frame (ResolveBatch)
        uint32_t j = 0, b = 1;      // frame j (0 = first generated) of a batch of b
        double leadMs = 0, stepMs = 0;
        bool direct = false;        // on arrival: SinkPace=off or a display-paced present (release_rule.h); no timer wait, no lead rule
        uint64_t seq = 0, ready = 0;        // capture mode: the frame's number, `fence` value of the library's work on it,
        xcap::Tag tag {};                   // ... and which batch it is in
    };

    static constexpr UINT kSlots = 12;      // staging textures: a 6x burst + the one being shown + the one being filled + slack
    static constexpr UINT kMaxQueue = kSlots - 3;

    const UINT appBuffers;
    const bool stable;                  // GetBuffer(i) = staging texture i (see the top)
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Device* dev = nullptr;
    ID3D12Resource* slot[kSlots] {};
    ID3D12CommandAllocator* alloc[kSlots] {};
    UINT64 allocFence[kSlots] {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 fenceValue = 0;
    HANDLE fenceEvent = nullptr;
    HANDLE libEvent = nullptr;          // the library's thread waiting for a copy (stable buffers); fenceEvent is the pacer's
    HANDLE alwaysSignaled = nullptr;    // what the library gets for GetFrameLatencyWaitableObject (see there)
    // GPU time of each copy (timestamps around it, read back when its allocator comes round again): g_copyGpuMs.
    ID3D12QueryHeap* qheap = nullptr;
    ID3D12Resource* qread = nullptr;
    UINT64 tsFreq = 0;
    bool tsPending[kSlots] {};
    ID3D12Resource* probe = nullptr;    // SINK_PROBE (harness): row 540 of each frame shown, read back when its slot comes round again
    UINT probePitch = 0;
    bool probePending[kSlots] {};
    uint64_t probeN[kSlots] {};

    std::mutex mu;
    std::condition_variable cvItem, cvSpace;
    std::deque<Item> q;
    bool stop = false;
    waitbound::Episode stall;           // bounded waits (wait_bound.h)
    std::atomic<bool> stallTripped { false };   // a wait ran out since the last Enqueue (the copy path sets it on the pacer thread)
    bool copySkipped = false;           // the pacer's last CopyToBackBuffer was skipped by the bound
    uint64_t in = 0;                    // frames accepted from the library
    uint64_t presented = 0;             // frames released on the real chain
    uint32_t burst = 1;
    uint32_t curCount = 0;              // frames of the burst coming in now
    bool lastFull = false;              // the last finished burst had all `burst` frames: only then are frames spaced
    LONGLONG lastReturn = 0;            // when the library's last Present returned (after any wait for room)
    LONGLONG lastBurstStart = 0;
    double interval = 0;                // ticks between burst starts, smoothed
    unsigned hitchRun = 0, offRun = 0;
    LONGLONG lastRelease = 0;
    HRESULT lastHr = S_OK;
    size_t maxDepth = 0;
    unsigned fullWaits = 0;             // times the library had to wait for room in the queue
    bool ok = false;
    bool blockedInBurst = false;        // the library waited for room in the queue since the last burst start (Observe)
    // The spacing between releases, ticks (0 = not known yet: frames go out as they come). Seeded from the burst interval, then steered by
    // the queue alone: a burst arriving while the last one is still queued (2+ frames) means too slow, 3% faster; the queue empty for more
    // than half a spacing before the burst arrives means too fast, 2% slower. The arrival times themselves cannot steer it: once the queue
    // is full the library is held up and its pace is ours.
    double sTicks = 0;
    unsigned cleanSamples = 0;
    LONGLONG emptyAt = 0;
    std::thread worker;

    // Schedule mode (see the top)
    PaceCfg cfg;
    bool sched = false;                 // schedule pacing in effect now (cfg.mode, and for Auto the burst size)
    pacelead::Lead lead;
    pacesched::ReadyInterval ri;
    pacesched::Lag lag;                 // the schedule's lag behind the GPU timeline (see the top)
    std::deque<pacesched::AppStamp> stamps;     // application Presents not yet matched to a burst
    LONGLONG lastStamp = 0, schedBase = 0;
    uint64_t stampsSeen = 0;
    bool leadOpen = false;              // a batch's lead is waiting for its EndFrame
    double openFrozen = 0, openStep = 0;

    // GPU stamps (see the top). A fence of the sink's own, signalled on the APPLICATION's queue (stampQueue) behind every stamped application Present; the
    // watcher thread publishes the time each value completed into gpuRing (under mu) and wakes the pacer if it waits for one.
    ID3D12Fence* stampFence = nullptr;
    HANDLE watchEvent = nullptr;
    ID3D12CommandQueue* stampQueue = nullptr;   // the application's queue (AddRef'd; SinkFactory::SetStampQueue): stampFence is signalled on it
    std::mutex wm;                      // the watcher sleeps on wcv until a value is signalled (no polling for values nobody signals)
    std::condition_variable wcv;
    uint64_t signalled = 0;             // wm: the last fence value Signal was called with
    pacesched::GpuBase gpuBase;         // mu: the GPU-minus-CPU offset and the misses in a row (a miss is based on the corrected CPU time)
    std::mutex sigMu;                   // the fence values are signalled in order (one game thread presents at a time in practice); taken before mu, never inside it
    uint64_t stampValue = 0;            // under sigMu: the last fence value handed out
    pacesched::GpuStampRing gpuRing;    // under mu
    std::condition_variable cvGpu;      // mu
    std::atomic<bool> wQuit { false };
    std::thread watcher;
    LONGLONG lastCpuIv = 0, lastGpuIv = 0;      // the previous resolved batch's CPU time and GPU stamp (interval statistics), under mu

    // One schedule batch: the frames of one application frame. Made by Plan when the batch's first frame arrives (everything but the base);
    // the base is set by ResolveBatch when the pacer thread reaches its first frame, so the GPU stamp of the Present can be used.
    struct Batch
    {
        uint64_t seq = 0, epoch = 0;
        pacesched::AppStamp stamp;      // the Present it belongs to (cpu = the arrival when no Present was found)
        LONGLONG iv = 0, step = 0, lead = 0, cap = 0, base = 0;
        double leadMs = 0, capMs = 0, lagMs = 0;
        bool resolved = false;
    };
    std::deque<Batch> batches;          // under mu; consecutive seq; the front ones are dropped as their frames go out
    uint64_t batchSeq = 0, epoch = 0;   // epoch: bumped by ResetSchedule; a batch of an older epoch does not touch schedBase
    bool batchValid = false;

    Batch* FindBatch(uint64_t seq)
    {
        if (batches.empty() || seq < batches.front().seq || seq > batches.back().seq)
            return nullptr;
        return &batches[static_cast<size_t>(seq - batches.front().seq)];
    }

    // mu held (l owns it), on the pacer thread, as the batch's first frame is about to be released: the batch's base. The Present's GPU
    // stamp if the fence has it, else (waiting for it for two app frame intervals at most, 4..50 ms) the CPU time of the Present. The
    // base is then smoothed as the own generator's (NextBase), with the lag it has now.
    // Returns the batch (looked up again after the wait: the lock is let go in it), or null if it is gone.
    Batch* ResolveBatch(std::unique_lock<std::mutex>& l, uint64_t seq)
    {
        Batch* bp = FindBatch(seq);
        if (!bp)
            return nullptr;
        if (bp->resolved)
            return bp;
        const uint64_t fv = bp->stamp.fence;
        LONGLONG g = 0;
        if (fv && !gpuRing.Get(fv, g) && !stop)
        {
            const double waitMs = (std::min)((std::max)(2.0 * ri.ms, 4.0), 50.0);
            cvGpu.wait_for(l, std::chrono::microseconds(static_cast<long long>(waitMs * 1000.0)), [&] { return stop || gpuRing.Get(fv, g); });
        }
        bp = FindBatch(seq);
        if (!bp)
            return nullptr;
        Batch& b = *bp;
        const bool gpu = fv && gpuRing.Get(fv, g);
        LONGLONG s = gpu ? g : b.stamp.cpu;
        const LONGLONG lagTicks = static_cast<LONGLONG>(lag.ms * Freq() / 1000.0);
        if (b.epoch == epoch)
        {
            // (a batch from before a reset must not touch the offset or the miss count either)
            schedBase = gpuBase.Next(schedBase, gpu, g, b.stamp.cpu, lagTicks, b.iv);
            b.base = schedBase;
        }
        else
            b.base = s + lagTicks;              // a batch from before a reset: its own stamp, the new state is not touched
        b.lagMs = lag.ms;
        b.resolved = true;
        if (gpu)
            ++g_schedGpu;
        else
        {
            ++g_schedCpu;
            if (fv)
                ++g_schedGpuMiss;
        }
        if (Collect())
        {
            std::lock_guard<std::mutex> gl(g_outMu);
            g_lagSum += lag.ms;
            g_lagMax = (std::max)(g_lagMax, lag.ms);
            ++g_lagN;
            if (gpu)
            {
                const double age = static_cast<double>(g - b.stamp.cpu) * 1000.0 / Freq();
                g_ageSum += age;
                g_ageMax = (std::max)(g_ageMax, age);
                ++g_ageN;
                if (lastCpuIv && lastGpuIv)
                {
                    const double dc = static_cast<double>(b.stamp.cpu - lastCpuIv) * 1000.0 / Freq(), dg = static_cast<double>(g - lastGpuIv) * 1000.0 / Freq();
                    g_ivCpu[0] += dc;
                    g_ivCpu[1] += dc * dc;
                    g_ivGpu[0] += dg;
                    g_ivGpu[1] += dg * dg;
                    ++g_ivN;
                }
            }
        }
        lastCpuIv = gpu ? b.stamp.cpu : 0;
        lastGpuIv = gpu ? g : 0;
        return bp;
    }

    // Called with mu held, right after Observe: the first frame of a burst takes the oldest application stamp and opens a batch
    // (base smoothed as the own pacer's, step from the smoothed interval, lead frozen); every frame gets its planned time.
    void Plan(LONGLONG arrived, Item& it)
    {
        if (curCount == 1)
        {
            batchValid = false;
            lag.EndFrame();             // falls with every application frame that arrives (the own generator: per app frame)
            if (stampsSeen >= 6)
            {
                // The newest application Present not later than this burst's first frame (by the CPU time of the Present, see PickStampBy);
                // older ones are dropped (an extra stamp must not shift the schedule by a frame for good). None: the arrival is the base.
                Batch b;
                b.stamp.cpu = arrived;
                pacesched::AppStamp picked;
                if (pacesched::PickStampBy(stamps, arrived, picked, [](const pacesched::AppStamp& a) { return a.cpu; }))
                    b.stamp = picked;
                else
                    ++g_schedNoStamp;
                b.seq = ++batchSeq;
                b.epoch = epoch;
                b.iv = static_cast<LONGLONG>(ri.ms * Freq() / 1000.0);
                const double stepMs = ri.ms / static_cast<double>(burst);
                b.step = static_cast<LONGLONG>(stepMs * Freq() / 1000.0);
                // the lead is at most a step (the own generator's rule); wideCap (test): n steps = an app frame minus one step
                b.capMs = cfg.wideCap ? stepMs * static_cast<double>(burst - 1) : stepMs;
                b.cap = static_cast<LONGLONG>(b.capMs * Freq() / 1000.0);
                b.leadMs = cfg.testLeadMs > 0 ? (std::min)(cfg.testLeadMs, 2.0 * ri.ms) : lead.Freeze(b.capMs);
                b.lead = static_cast<LONGLONG>(b.leadMs * Freq() / 1000.0);
                b.cap = pacesched::LeadCap(b.cap, b.lead, cfg.testLeadMs > 0);     // a fixed test lead is not cut to a step
                batches.push_back(b);
                while (batches.size() > 64)
                    batches.pop_front();            // (frames of a dropped batch go out on the burst spacing)
                batchValid = true;
                ++g_schedBatches;
                if (Collect())
                {
                    std::lock_guard<std::mutex> l(g_outMu);
                    g_leadMin = (std::min)(g_leadMin, b.leadMs);
                    g_leadMax = (std::max)(g_leadMax, b.leadMs);
                }
            }
        }
        if (!batchValid || batches.empty())
            return;
        const Batch& cb = batches.back();
        it.sched = true;
        it.j = curCount - 1;
        it.b = burst;
        it.batch = cb.seq;
        it.step = cb.step;
        it.leadMs = cb.leadMs;
        it.stepMs = cb.capMs;           // the lead's cap: EndFrame limits the lead to it
        if (it.j < 8 && Collect())      // how long after the game's Present each frame of the burst arrives (is Intel's own spacing wider than our step?)
        {
            const double off = static_cast<double>(arrived - cb.stamp.cpu) * 1000.0 / Freq();
            g_arrSum[it.j] = g_arrSum[it.j].load() + off;
            g_arrMax[it.j] = (std::max)(g_arrMax[it.j].load(), off);
            ++g_arrN[it.j];
        }
    }

    // mu held, after the mode or the burst size changed: whether schedule pacing is in effect now (Auto: where it is not worse than the burst spacing)
    void UpdateSched()
    {
        const bool was = sched;
        sched = burst > 1 && cfg.mode != PaceMode::Off && (cfg.mode == PaceMode::Schedule || (cfg.mode == PaceMode::Auto && burst <= kAutoMaxBurst));
        if (!cap && (cfg.mode == PaceMode::Schedule || cfg.mode == PaceMode::Auto) && burst > 1 && (sched != was || !logged) && g_log)
        {
            logged = true;
            g_log("sink: %u frames per application frame: pacing by %s (%s)", burst, sched ? "the schedule" : "the burst interval",
                  cfg.mode == PaceMode::Auto ? "auto" : "forced");
        }
    }
    bool logged = false;

    // Display-paced frames (release_rule.h): the committed state, for the one log line per change. mu held.
    bool displayPaced = false;
    unsigned dpRun = 0;                 // consecutive queued frames that disagree with the committed state
    LONGLONG lastDpLog = 0;
    unsigned dpLogSkipped = 0;

    // mu held: the frame about to be queued has sync/flags. Returns true when it goes out on arrival (Off, or paced by the display).
    // Such a frame is taken out of ALL the pacing state: Observe (burst interval, spacing) and Plan (schedule, stamps, lead) never see
    // it, and Run gives it no lateness for the lead rule. The per-frame decision is always taken from the frame's own sync/flags.
    // The STATE change (reset of the burst/schedule state, which was measured on a different stream, and the log line) has hysteresis:
    // a stream that mixes the two per frame (generated frames sync 0, the real frame sync 1) would otherwise reset on every flip, so
    // the new state must hold for burst + 1 queued frames in a row (at least 2) before it counts.
    bool NoteRelease(UINT sync, UINT flags)
    {
        const ReleaseKind rel = ReleaseRule(sync, flags, cfg.mode);
        const bool dp = rel == ReleaseKind::OnArrivalDisplay;
        const LONGLONG now = Now();
        if (dp == displayPaced)
            dpRun = 0;
        else if (++dpRun >= (std::max)(2u, burst + 1))
        {
            dpRun = 0;
            displayPaced = dp;
            ResetBurstState();
            ResetSchedule();
            LogDisplayPaced(now, sync, flags);
        }
        if (dpLogSkipped && now - lastDpLog >= Freq())
            LogDisplayPaced(now, sync, flags);      // a change was not logged (too soon after the last line): say what holds now
        return rel != ReleaseKind::Paced;
    }
    // One line per change, and not more than one per second (a game that alternates quickly must not flood the log); a line that was
    // held back is written, with the state that holds by then, on the first frame a second after the last line.
    void LogDisplayPaced(LONGLONG now, UINT sync, UINT flags)
    {
        if (!g_log)
            return;
        if (lastDpLog && now - lastDpLog < Freq())
        {
            ++dpLogSkipped;
            return;
        }
        lastDpLog = now;
        dpLogSkipped = 0;
        if (displayPaced)
            g_log("sink: display-paced (sync interval %u, flags 0x%x): frames go out as they come", sync, flags);
        else
            g_log("sink: paced again (sync interval %u, flags 0x%x)", sync, flags);
    }

    void ResetBurstState()      // mu held: forget the measured burst interval and spacing (a new burst size, or the stream changed)
    {
        curCount = 0;
        lastFull = false;
        lastBurstStart = 0;
        interval = 0;
        hitchRun = offRun = 0;
        sTicks = 0;
        cleanSamples = 0;
        emptyAt = 0;
    }

    void ResetSchedule()        // mu held: a new burst size, a new chain size
    {
        stamps.clear();
        batchValid = false;
        schedBase = 0;
        leadOpen = false;
        ++epoch;                        // batches already planned stay for their queued frames but do not touch the new state
        lastCpuIv = lastGpuIv = 0;
        gpuBase.Reset();
        lag.ms = 0;
    }

    IDXGISwapChain4* real() const { return r; }

    // Called with mu held, as a frame comes in.
    void Observe(LONGLONG t)
    {
        if (burst <= 1)
            return;
        // Within a burst the library's frames come at most interval / burst apart (1.3.4.95 at 30 fps 6x: ~5.4 ms each, sometimes a
        // few back to back; measured from the last return so a wait for room does not split it); a frame of its own an interval
        // apart. The split is halfway between the two; until the interval is known, bursts are counted only.
        const double split = interval * (1.0 + 1.0 / burst) / 2;
        if (lastBurstStart && curCount < burst && (interval <= 0 || static_cast<double>(t - lastReturn) <= split))
        {
            ++curCount;
            return;
        }
        const bool full = curCount >= burst;   // the burst that ends here
        curCount = 1;
        // A burst during which the library had to wait for room in the queue says how fast WE release, not how fast the game
        // delivers: taken as the pace it made the spacing ever longer (harness 30 fps: interval 33 -> 160 ms). Left out; the last
        // good value stays, and the queue then drains because the spacing is shorter than the arrival.
        const bool blocked = blockedInBurst;
        blockedInBurst = false;
        if (sTicks > 0 && full && lastFull)     // only a burst that was spaced says whether the spacing is right
        {
            if (q.size() >= 2)
                sTicks *= 0.97;
            else if (q.empty() && emptyAt && static_cast<double>(t - emptyAt) > 0.5 * sTicks)
                sTicks *= 1.02;
        }
        if (lastBurstStart && Collect() && EnvSet("SINK_TRACE2"))
            fprintf(stdout, "sink: burst start +%.2f ms, blocked %d, queued %zu\n", static_cast<double>(t - lastBurstStart) * 1000.0 / Freq(), blocked ? 1 : 0, q.size());
        if (lastBurstStart && !blocked)
        {
            const double dt = static_cast<double>(t - lastBurstStart);
            const double ms = dt * 1000.0 / Freq();
            if (ms > 0.3 && ms < 250)
            {
                if (interval <= 0)
                    interval = dt;
                else if (dt > 1.5 * interval && hitchRun < 2)
                    ++hitchRun;                 // one stutter does not stretch the spacing
                else
                {
                    hitchRun = 0;
                    if (dt > 1.3 * interval || dt * 1.3 < interval)
                    {
                        if (++offRun >= 3)
                        {
                            interval = dt;      // the game's pace changed for good
                            offRun = 0;
                        }
                    }
                    else
                    {
                        offRun = 0;
                        interval += (dt - interval) / 8;
                    }
                }
            }
            else
                interval = 0;                   // a pause: start over
        }
        if (lastBurstStart && !blocked && full)
            ++cleanSamples;
        if (sTicks <= 0 && cleanSamples >= 4 && interval > 0)
            sTicks = interval / burst;
        lastFull = full;
        lastBurstStart = t;
    }

    // Waits for the copy fence within `ms`; false when it ran out (the caller must not touch what the GPU may still use). The teardown
    // keeps the longer 2 s (what follows frees the slots).
    bool WaitFence(UINT64 v, DWORD ms = 2000)
    {
        return WaitFenceOn(v, ms, fenceEvent);
    }
    // (the loop is waitbound::WaitReached: a late event of an earlier registration must not end it)
    bool WaitFenceOn(UINT64 v, DWORD ms, HANDLE ev)
    {
        return waitbound::WaitReached(
            v, ms, [&] { return fence->GetCompletedValue(); }, [&](uint64_t x) { fence->SetEventOnCompletion(x, ev); },
            [&](unsigned w) { WaitForSingleObject(ev, w); });
    }

    // A wait ran into its bound (wait_bound.h; the sink's bounds are fixed, 500 ms or the short slice while stalled, not WaitBoundMs): logged
    // once per episode; the frame that timed out is dropped (or goes on without its wait), the thread is not held. A timeout while already
    // stalled is no new trip (it neither logs nor restarts the recovery). The episode ends by itself, see waitbound::Episode.
    void NoteStall(const char* what)
    {
        stallTripped.store(true, std::memory_order_relaxed);
        if (!stall.Stalled() && stall.Trip() && g_log)
            g_log("sink: waits: %s for %u ms without an answer - frames that time out are dropped, the rest are shown (back to normal by itself)",
                  what, waitbound::kGpuWaitMs);
    }
    void NoteGood()
    {
        if (stallTripped.exchange(false, std::memory_order_relaxed))
            return;
        if (stall.Good() && g_log)
            g_log("sink: waits: the stall is over");
    }

    void ReleaseSlots()
    {
        if (fence && fenceValue)
            WaitFence(fenceValue);
        for (UINT i = 0; i < kSlots; ++i)
            if (slot[i])
                slot[i]->Release(), slot[i] = nullptr;
    }

    // Staging textures with the description of the real chain's buffers (so the library's work on them is the same as on the real ones).
    bool MakeSlots()
    {
        ID3D12Resource* b0 = nullptr;
        if (FAILED(r->GetBuffer(0, IID_PPV_ARGS(&b0))) || !b0)
            return false;
        D3D12_RESOURCE_DESC rd = b0->GetDesc();
        D3D12_HEAP_PROPERTIES hp {};
        b0->GetHeapProperties(&hp, nullptr);
        b0->Release();
        hp = { D3D12_HEAP_TYPE_DEFAULT };
        for (UINT i = 0; i < kSlots; ++i)
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&slot[i]))))
                return false;
        return true;
    }

    bool Init(IUnknown* queueUnknown, ID3D12CommandQueue* stampQ)
    {
        if (stable && appBuffers > kSlots)
            return false;
        if (!queueUnknown || FAILED(queueUnknown->QueryInterface(IID_PPV_ARGS(&queue))) || !queue)
            return false;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))))
            return false;
        for (UINT i = 0; i < kSlots; ++i)
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[i]))))
                return false;
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], nullptr, IID_PPV_ARGS(&list))))
            return false;
        list->Close();
        if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return false;
        // GPU stamps need the application's queue on the sink's device; otherwise the schedule is based on the CPU times (counted)
        if (stampQ)
        {
            ID3D12Device* sd = nullptr;
            if (SUCCEEDED(stampQ->GetDevice(IID_PPV_ARGS(&sd))) && sd)
            {
                if (sd == dev && SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&stampFence))))
                {
                    watchEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (watchEvent)
                    {
                        stampQueue = stampQ;        // kept only when GPU stamps really run
                        stampQueue->AddRef();
                    }
                    else
                    {
                        stampFence->Release();
                        stampFence = nullptr;
                    }
                }
                sd->Release();
            }
        }
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        libEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        alwaysSignaled = CreateEventW(nullptr, TRUE, TRUE, nullptr);
        D3D12_QUERY_HEAP_DESC qd { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * kSlots, 0 };
        D3D12_HEAP_PROPERTIES rb { D3D12_HEAP_TYPE_READBACK };
        D3D12_RESOURCE_DESC bd {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 2 * kSlots * sizeof(UINT64);
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&qheap))) ||
            FAILED(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&qread))) ||
            FAILED(queue->GetTimestampFrequency(&tsFreq)))
            qheap = nullptr;        // no timing, the copy still works
        if (!fenceEvent || !libEvent || !MakeSlots())
            return false;
        const DXGI_FORMAT f = slot[0]->GetDesc().Format;
        if (Collect() && EnvSet("SINK_PROBE") && (f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB))
        {
            probePitch = (static_cast<UINT>(slot[0]->GetDesc().Width) * 4 + 255) & ~255u;
            D3D12_RESOURCE_DESC pd = bd;
            pd.Width = static_cast<UINT64>(probePitch) * kSlots;
            if (FAILED(dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &pd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&probe))))
                probe = nullptr;
        }
        return true;
    }

    // Staging texture `a` (frame `n`) into the real chain's current back buffer, on the chain's queue.
    bool CopyToBackBuffer(UINT a, uint64_t n)
    {
        copySkipped = false;
        if (allocFence[a] && !WaitFence(allocFence[a], waitbound::kGpuWaitMs))
        {
            // The copy that last used this slot's allocator is still running: not reset. The frame is not shown (the next one is).
            NoteStall("a copy's allocator was still in use by the GPU");
            copySkipped = true;
            return false;
        }
        if (probePending[a])
        {
            void* p = nullptr;
            const D3D12_RANGE rr { a * probePitch, (a + 1) * probePitch }, none { 0, 0 };
            int x = -1;
            if (SUCCEEDED(probe->Map(0, &rr, &p)))
            {
                const uint8_t* px = static_cast<const uint8_t*>(p) + a * probePitch;
                for (UINT i = 0; i < probePitch / 4 && x < 0; ++i)
                    if (px[4 * i] > 180 && px[4 * i + 1] > 150 && px[4 * i + 2] < 110)
                        x = static_cast<int>(i);
                probe->Unmap(0, &none);
            }
            std::lock_guard<std::mutex> l(g_outMu);
            if (g_probeRows.size() < kProbeRows && EnvSet("SINK_PROBE_DUMP") && SUCCEEDED(probe->Map(0, &rr, &p)))
            {
                const uint8_t* row = static_cast<const uint8_t*>(p) + a * probePitch;
                g_probeRows.push_back({ probeN[a], std::vector<uint8_t>(row, row + probePitch) });
                probe->Unmap(0, &none);
            }
            g_probe.push_back({ probeN[a], x });
            probePending[a] = false;
        }
        if (tsPending[a] && qread && tsFreq)
        {
            void* p = nullptr;
            const D3D12_RANGE rr { a * 16, a * 16 + 16 }, none { 0, 0 };
            if (SUCCEEDED(qread->Map(0, &rr, &p)))
            {
                const UINT64* ts = reinterpret_cast<const UINT64*>(static_cast<const uint8_t*>(p) + a * 16);
                if (ts[1] > ts[0])
                {
                    std::lock_guard<std::mutex> l(g_outMu);
                    g_copyGpuMs.push_back(static_cast<double>(ts[1] - ts[0]) * 1000.0 / static_cast<double>(tsFreq));
                }
                qread->Unmap(0, &none);
            }
            tsPending[a] = false;
        }
        ID3D12Resource* bb = nullptr;
        if (FAILED(r->GetBuffer(r->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb))) || !bb)
            return false;
        alloc[a]->Reset();
        list->Reset(alloc[a], nullptr);
        const bool timed = qheap && Collect();     // GPU timing in the test harness only
        if (timed)
            list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * a);
        D3D12_RESOURCE_BARRIER b[2] {};
        b[0].Transition = { slot[a], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE };
        b[1].Transition = { bb, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST };
        b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        list->ResourceBarrier(2, b);
        list->CopyResource(bb, slot[a]);
        if (probe)
        {
            const D3D12_RESOURCE_DESC d = slot[a]->GetDesc();
            D3D12_TEXTURE_COPY_LOCATION dst { probe, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, src { slot[a], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
            dst.PlacedFootprint = { static_cast<UINT64>(a) * probePitch, { d.Format, static_cast<UINT>(d.Width), 1, 1, probePitch } };
            src.SubresourceIndex = 0;
            const UINT row = d.Height / 2;
            const D3D12_BOX box { 0, row, 0, static_cast<UINT>(d.Width), row + 1, 1 };
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
            probePending[a] = true;
            probeN[a] = n;
        }
        std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
        std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
        list->ResourceBarrier(2, b);
        if (timed)
        {
            list->EndQuery(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * a + 1);
            list->ResolveQueryData(qheap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * a, 2, qread, a * 16);
            tsPending[a] = true;
        }
        list->Close();
        ID3D12CommandList* lists[] = { list };
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, ++fenceValue);
        allocFence[a] = fenceValue;
        bb->Release();
        return true;
    }

    void Run()
    {
        for (;;)
        {
            Item it {};
            long long target;
            uint64_t n;
            double itemLagMs = 0;       // the lag its batch was scheduled with (the lag rule raises from it)
            bool haveBatch = false;     // its batch was found (no lag is learned from a frame whose schedule is unknown)
            uint64_t itemEpoch = 0;     // ... and from before a reset: its batch's epoch must still be the schedule's
            {
                std::unique_lock<std::mutex> l(mu);
                cvItem.wait(l, [&] { return stop || !q.empty(); });
                if (q.empty())
                    return;
                it = q.front();
                n = presented;
                LONGLONG now = Now();
                const double spacing = burst > 1 && lastFull ? sTicks : 0;
                Batch* bp = it.sched && !it.direct ? ResolveBatch(l, it.batch) : nullptr;   // may wait for the GPU stamp (the lock is let go meanwhile; only this thread pops the queue)
                if (bp)
                    now = Now();                // (ResolveBatch may have waited up to 50 ms)
                if (it.direct)
                    target = now;               // SinkPace=off or display-paced: on arrival (its copy still comes first, below)
                else if (bp)
                {
                    itemLagMs = bp->lagMs;
                    itemEpoch = bp->epoch;
                    haveBatch = true;
                    // a late frame: on arrival, never closer than half a step to the last
                    target = pacesched::Bound(bp->base + pacelead::Offset(bp->lead, bp->step, it.j + 1, bp->cap), it.step, lastRelease);
                }
                else if (spacing <= 0)
                    target = now;               // frame generation off or not running (short bursts), or the pace not known yet: as it comes
                else
                {
                    const double s = spacing;
                    target = lastRelease ? lastRelease + static_cast<LONGLONG>(s) : now;
                    if (target < now - static_cast<LONGLONG>(2 * s))
                        target = now;           // after a stall do not catch up in a bunch
                }
            }
            if (scproxy::g_enabled && n % 60 == 0 && EnvSet("SINK_TRACE"))
            {
                std::lock_guard<std::mutex> l(mu);
                fprintf(stdout, "sink: released %llu, queued %zu, burst %u, interval %.2f ms, wait %.2f ms\n", static_cast<unsigned long long>(n), q.size(), burst,
                        interval * 1000.0 / Freq(), static_cast<double>(target - Now()) * 1000.0 / Freq());
            }
            WaitUntil(target);
            HRESULT hr = S_OK;
            const LONGLONG c0 = scproxy::Qpc();
            const bool copied = CopyToBackBuffer(it.slot, n);
            scproxy::AddTime("sink.copy", c0);
            // Only our own GPU wait counts as late for the lead rule (as in the own generator): a frame that ARRIVED after its time (the library
            // or the game was late) is presented on arrival and does not raise the lead.
            // Schedule mode: the Present waits for the frame's own GPU work (so it never queues behind it in the swap chain, as the own
            // generator's PresentReal); a generated frame whose work was still running at its time is "late" for the lead rule
            double lateMs = 0;
            if (copied && it.sched)
            {
                const LONGLONG w0 = Now();
                WaitFence(allocFence[it.slot], waitbound::kGpuWaitMs);
                const LONGLONG w1 = Now();
                lateMs = (std::min)(static_cast<double>(w1 - w0) * 1000.0 / Freq(), (std::max)(0.0, static_cast<double>(w1 - target) * 1000.0 / Freq()));
            }
            if (!copied)
                hr = copySkipped ? S_OK : DXGI_ERROR_INVALID_CALL;     // (a frame dropped by the bound is not an error for the library)
            else
            {
                const LONGLONG p0 = scproxy::Qpc();
                hr = real()->Present(it.sync, it.flags);
                scproxy::AddTime("sink.realPresent", p0);
            }
            const LONGLONG t = Now();
            if (lastRelease && Collect())
            {
                std::lock_guard<std::mutex> l(g_outMu);
                g_outGaps.push_back(static_cast<double>(t - lastRelease) * 1000.0 / Freq());
            }
            if (Collect() && EnvSet("XEFG_CUDA_PACELOG"))
            {
                std::lock_guard<std::mutex> l(g_outMu);
                g_outTimes.push_back(static_cast<double>(t) * 1000.0 / Freq());
            }
            lastRelease = t;
            std::lock_guard<std::mutex> l(mu);
            if (it.sched)
            {
                if (it.j == 0)
                {
                    if (leadOpen)
                        lead.EndFrame(openFrozen, openStep);    // the batch before it was short: close its lead first
                    leadOpen = it.leadMs > 0;
                    openFrozen = it.leadMs;
                    openStep = it.stepMs;
                }
                if (it.j + 1 < it.b)
                {
                    ++g_schedFrames;
                    // the lead goes first, the lag is the overflow: only when PaceLead is off, a fixed test lead is set, or the batch's lead was already
                    // at its cap (a step; Freeze returned the cap of its time, which a growing interval has left a hair above, so with a tolerance)
                    if (haveBatch && itemEpoch == epoch && (cfg.testLeadMs > 0 || !lead.On() || it.leadMs >= it.stepMs - pacelead::kLateMs))
                        lag.Late(itemLagMs, lateMs, ri.ms, cfg.maxLag);
                    if (leadOpen && lateMs > pacelead::kLateMs)
                    {
                        ++g_schedLate;
                        if (it.j < 8)
                        {
                            ++g_lateJ[it.j];
                            g_lateJSum[it.j] = g_lateJSum[it.j].load() + lateMs;
                        }
                        lead.Late(lateMs);
                    }
                }
                else
                {
                    if (leadOpen)
                    {
                        lead.EndFrame(openFrozen, openStep);
                        leadOpen = false;
                    }
                }
                while (!batches.empty() && batches.front().seq < it.batch)
                    batches.pop_front();        // the batches before this one are done
            }
            ++presented;
            if (FAILED(hr))
                lastHr = hr;
            q.pop_front();
            if (q.empty())
                emptyAt = Now();                // drained: how long it stays so before the next burst is the slack (Observe)
            cvSpace.notify_all();
        }
    }

    // True when the pacer has nothing left: an item stays in q until its copy and present are done (it is popped last), so an empty q is
    // an idle pacer. 10 s, long on purpose: what follows (ResizeBuffers) frees the slots the pacer may be using. False on a timeout.
    bool Drain()
    {
        std::unique_lock<std::mutex> l(mu);
        return waitbound::WaitFor(l, cvSpace, waitbound::kIdleWaitMs, [&] { return q.empty() || stop; });
    }

    // The GPU stamp watcher (see the top), as the own generator's (xefg_own.h, StartPresenter): a thread of its own, so a busy pacer does
    // not stamp late. It takes the fence's values in order (1, 2, ...); each is stamped when its completion event fires (the value is
    // re-read after every wake: a wake left over from an earlier registration must not stamp a frame that is not done yet) and published
    // under mu. A value nobody signalled yet is just waited for (the 50 ms timeout re-registers, which also lets Release stop it).
    void Watch()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        uint64_t f = 1;
        while (!wQuit)
        {
            {
                // nothing to register for until Signal was called with f (SinkGpuStamps=0, burst/off, FG off: this thread sleeps for good)
                std::unique_lock<std::mutex> wl(wm);
                wcv.wait(wl, [&] { return wQuit.load() || signalled >= f; });
            }
            if (wQuit)
                break;
            const UINT64 done = stampFence->GetCompletedValue();
            if (done == UINT64_MAX)
            {
                Sleep(50);                  // device removed: no stamps (the pacer falls back to the CPU times)
                continue;
            }
            if (done < f)
            {
                stampFence->SetEventOnCompletion(f, watchEvent);
                WaitForSingleObject(watchEvent, 50);
                continue;
            }
            const LONGLONG t = Now();
            {
                std::lock_guard<std::mutex> l(mu);
                gpuRing.Publish(f, t);
            }
            cvGpu.notify_all();
            ++f;
        }
    }

    // ---- capture mode (see the top) ----
    struct Held                         // the host's release fence of a staging texture (null: free)
    {
        ID3D12Fence* f = nullptr;
        UINT64 v = 0;
        bool Done() const { return !f || f->GetCompletedValue() >= v; }
    };
    const std::shared_ptr<xcap::Reg> cap = xcap::Current();     // null: not a capture chain
    const std::shared_ptr<xcap::Feed> feed = cap ? std::make_shared<xcap::Feed>() : nullptr;
    Held held[kSlots];                  // mu
    uint64_t capSeq = 0;                // mu
    uint32_t largestBatch = 1;          // mu: the most frames one Present of the host had, for MaxHeld
    HRESULT capDead = S_OK;             // mu: given up (host timeout, device removed): every further Present fails with it
    bool closing = false;               // mu: the context is being destroyed
    bool inCall = false;                // mu: the callback is running
    bool libEventPending = false;       // mu: a wait for a fence of the host's was given up with libEvent registered on it

    UINT Ring() const { return stable ? appBuffers : kSlots; }  // the textures the library goes round

    // How many textures a host can keep, releasing the oldest only when the next one is handed to it (mu held). The library can
    // draw frame i once frame i - Ring() is released, and a frame is handed over only when what it is is known:
    //   DLSS-G (the count is announced): a generated frame i once i + 1 has arrived, and i + 1 arrives once the Present of i
    //     returned, i.e. once the texture of i + 1 - Ring() is released. With k kept, that is i - 1 - k at the latest: k = Ring() - 2.
    //   Intel (the count is known when the game's Present has returned): the first of a batch of B once the last one has arrived
    //     and the library's Present returned. The Present of the last one, i + B - 1, waits for the texture of i + B - Ring():
    //     k = Ring() - B - 1.
    // With a DLSS-G chain of 2 buffers it is 0: 1 is said, and a texture kept past its callback stalls that one.
    uint32_t MaxHeld() const
    {
        const uint32_t less = stable ? 2 : largestBatch + 1;
        return Ring() > less ? Ring() - less : 1;
    }

    // mu held by l: waits until done(), a host that is behind. h: the fence done() looks at (slept on); else cvSpace. False: not done
    // (the chain is going away, the device is removed, or the bound ran out - then the chain is dead).
    template <class Done> bool CapWait(std::unique_lock<std::mutex>& l, const Held* h, Done done)
    {
        // asked before done(): on a removed device every fence reads as reached
        const auto removed = [&] {
            if (fence->GetCompletedValue() != UINT64_MAX)
                return false;
            if (capDead == S_OK)
            {
                capDead = DXGI_ERROR_DEVICE_REMOVED;
                ++xcap::g_n.deviceRemoved;
            }
            return true;
        };
        if (removed())
            return false;
        if (done())
            return true;
        const ULONGLONG t0 = GetTickCount64();
        unsigned reported = 0;
        bool freed = false;
        ++feed->blocked;
        while (!(freed = done()))
        {
            const ULONGLONG ms = GetTickCount64() - t0;
            if (stop || removed() || capDead != S_OK)
                break;
            if (ms >= (closing ? xcap::kClosingMs : xcap::g_giveUpMs))
            {
                if (!closing)
                {
                    capDead = DXGI_ERROR_DEVICE_HUNG;
                    if (xcap::g_log)
                        xcap::g_log("capture: the host did not take or release a frame for %llu ms - this swap chain gives up", ms);
                }
                break;
            }
            if (ms >= static_cast<ULONGLONG>(xcap::g_waitMs) * (reported + 1))
            {
                ++reported;
                ++xcap::g_n.timeouts;
                if (xcap::g_log && reported == 1)
                    xcap::g_log("capture: waiting for the host for %llu ms", ms);
            }
            if (h)
            {
                h->f->SetEventOnCompletion(h->v, libEvent);
                l.unlock();
                WaitForSingleObject(libEvent, 20);
                l.lock();
            }
            else
                cvSpace.wait_for(l, std::chrono::milliseconds(20));
        }
        --feed->blocked;
        if (!freed && h && h->f->GetCompletedValue() < h->v)
            libEventPending = true;     // the host's fence may still set it
        return freed && !removed();
    }

    // The library's Present: the frame goes into the queue and, when this returns S_OK, the texture it draws into next is free. A chain
    // that gave up or is being destroyed returns an error: the texture may still be the host's.
    HRESULT EnqueueCapture()
    {
        std::unique_lock<std::mutex> l(mu);
        const uint64_t seq = ++capSeq;
        ++xcap::g_n.presented;
        const auto refused = [&] { return capDead != S_OK ? capDead : DXGI_ERROR_INVALID_CALL; };
        if (capDead != S_OK || closing || !CapWait(l, nullptr, [&] { return q.size() < kMaxQueue; }))
        {
            // the library drew this frame all the same: the teardown's wait for `fence` must cover that work
            queue->Signal(fence, ++fenceValue);
            ++xcap::g_n.lost;
            return refused();
        }
        Item item {};
        item.slot = static_cast<UINT>(in % Ring());
        item.seq = seq;
        // behind the library's work for this frame on its queue, as a real Present would be
        item.ready = fenceValue + 1;
        if (FAILED(queue->Signal(fence, item.ready)))
        {
            // the host would wait for a value that never comes: the frame is not handed over, the chain is over
            if (capDead == S_OK)
            {
                capDead = DXGI_ERROR_DEVICE_REMOVED;
                ++xcap::g_n.deviceRemoved;
            }
            ++xcap::g_n.lost;
            return capDead;
        }
        fenceValue = item.ready;
        item.tag = feed->Arrive();
        q.push_back(std::move(item));
        ++in;
        maxDepth = (std::max)(maxDepth, q.size());
        cvItem.notify_one();
        const UINT next = static_cast<UINT>(in % Ring());
        bool free = CapWait(l, nullptr, [&] { return q.size() < Ring(); });   // the next texture was handed over
        if (free)
        {
            const Held h = held[next];                                  // only this thread and the teardown replace it from here
            if (h.f)
                h.f->AddRef();
            free = CapWait(l, &h, [&] { return h.Done(); });
            if (h.f)
                h.f->Release();
        }
        return free && !closing ? S_OK : refused();
    }

    void RunCapture()
    {
        const D3D12_RESOURCE_DESC none {};
        for (;;)
        {
            Item it {};
            {
                std::unique_lock<std::mutex> l(mu);
                cvItem.wait(l, [&] { return stop || !q.empty(); });
                if (q.empty())
                    return;
                it = q.front();
            }
            F5LowCaptureFrame f {};
            f.structSize = sizeof(f);
            feed->Resolve(it.tag, f);
            D3D12_RESOURCE_DESC d = none;
            {
                std::lock_guard<std::mutex> l(mu);
                f.texture = slot[it.slot];          // ResizeBuffers drains the queue before it replaces the textures
                inCall = !closing && capDead == S_OK;
                if (inCall)
                    d = f.texture->GetDesc();
                largestBatch = (std::max)({ largestBatch, burst, f.count });
                f.maxHeld = MaxHeld();
            }
            F5LowCaptureRelease rel {};
            bool given = false;
            if (inCall)
            {
                f.state = D3D12_RESOURCE_STATE_COMMON;
                f.width = static_cast<uint32_t>(d.Width);
                f.height = d.Height;
                f.format = d.Format;
                f.readyFence = fence;
                f.readyValue = it.ready;
                f.sequence = it.seq;
                given = xcap::Call(*cap, f, rel);
            }
            if (rel.fence)
                rel.fence->AddRef();
            ID3D12Fence* old = nullptr;
            {
                std::lock_guard<std::mutex> l(mu);
                old = held[it.slot].f;
                held[it.slot] = { rel.fence, rel.value };
                inCall = false;
                ++presented;
                q.pop_front();
                if (given)
                {
                    ++xcap::g_n.delivered;
                    if (f.kind == F5LOW_CAPTURE_FRAME_UNKNOWN)
                        ++xcap::g_n.unknown;
                }
                else
                    ++xcap::g_n.lost;
            }
            cvSpace.notify_all();
            if (old)
                old->Release();
        }
    }

    // Waits for the host to release every texture (ms at most); the ones it did release are forgotten
    bool WaitHeld(unsigned ms)
    {
        const ULONGLONG end = GetTickCount64() + ms;
        for (;;)
        {
            ID3D12Fence* done[kSlots] {};
            bool all = true;
            {
                std::lock_guard<std::mutex> l(mu);
                for (UINT i = 0; i < kSlots; ++i)
                    if (held[i].Done())
                        done[i] = held[i].f, held[i] = {};
                    else
                        all = false;
            }
            for (ID3D12Fence* f : done)
                if (f)
                    f->Release();
            if (all)
                return true;
            if (GetTickCount64() >= end)
            {
                ++xcap::g_n.timeouts;
                return false;
            }
            Sleep(1);
        }
    }

public:
    const std::shared_ptr<xcap::Feed>& CaptureFeed() const { return feed; }

    // A reference unless the last one is gone already (a Release on its way to the destructor)
    bool TryAddRef()
    {
        ULONG n = rc.load();
        while (n && !rc.compare_exchange_weak(n, n + 1))
        {
        }
        return n != 0;
    }

    // The context is being destroyed: no further call of the host, and no long wait for it
    void CaptureAbort()
    {
        if (!cap)
            return;
        feed->Abort();
        std::unique_lock<std::mutex> l(mu);
        closing = true;
        if (!xcap::t_inCallback)
            cvSpace.wait_for(l, std::chrono::seconds(2), [&] { return !inCall; });
    }

    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* c) override
    {
        if (!cap || !c)
            return scproxy::LogSwapChain::GetLastPresentCount(c);
        std::lock_guard<std::mutex> l(mu);
        *c = static_cast<UINT>(capSeq);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override
    {
        if (!cap || !s)
            return scproxy::LogSwapChain::GetFrameStatistics(s);
        std::lock_guard<std::mutex> l(mu);
        *s = {};        // nothing reaches the screen: every frame presented counts as shown, now
        s->PresentCount = s->PresentRefreshCount = s->SyncRefreshCount = static_cast<UINT>(capSeq);
        s->SyncQPCTime.QuadPart = Now();
        return S_OK;
    }

    // queueUnknown: what the library gave CreateSwapChainForHwnd (the chain's command queue). ok() false: not a D3D12 queue, use the real chain as it is.
    // stampQ: the application's queue, for the GPU stamps (null: CPU stamps). queueUnknown is the LIBRARY's queue for its chain (the copies run on it).
    SinkSwapChain(IDXGISwapChain4* realChain, UINT appCount, IUnknown* queueUnknown, bool stableBuffers, ID3D12CommandQueue* stampQ = nullptr)
        : scproxy::LogSwapChain(realChain), appBuffers(appCount), stable(stableBuffers)
    {
        ok = Init(queueUnknown, stampQ);
        if (ok)
            worker = std::thread([this] { cap ? RunCapture() : Run(); });
        if (ok && stampFence && watchEvent)
            watcher = std::thread([this] { Watch(); });
    }
    bool Ok() const { return ok; }
    ID3D12CommandQueue* LibraryQueue() const { return queue; }      // (logging) the queue the library made the chain with
    ID3D12CommandQueue* StampQueue() const { return stampQueue; }   // (logging) null: no GPU stamps

    // Frames per application frame (generated + its own); 1 = frame generation off.
    void SetBurst(uint32_t count)
    {
        std::lock_guard<std::mutex> l(mu);
        const uint32_t nb = count ? count : 1;
        if (nb == burst)
            return;         // the pacing state (interval, spacing) is only reset by a real change
        burst = nb;
        if (feed)
            feed->Changed();        // capture mode: the next batch is not credited to a source frame
        UpdateSched();
        ResetSchedule();
        ResetBurstState();
    }

    // The pacing mode and the lead rule's setting (PaceLead: automatic, else fixedMs, 0 = off)
    void SetPace(const PaceCfg& c)
    {
        std::lock_guard<std::mutex> l(mu);
        cfg = c;
        displayPaced = false;           // the next frame decides again (Off must not log "paced again" for a state it never had)
        dpRun = 0;
        dpLogSkipped = 0;
        lead.automatic = c.leadAuto;
        lead.fixedMs = c.leadFixedMs;
        UpdateSched();
        ResetSchedule();
    }
    // The game side's Present call at `t` (QPC): the base of the next batch (see the top)
    // With GPU stamps (SinkGpuStamps, default) the call also signals the stamp fence on the APPLICATION's queue (stampQueue, not the library's
    // chain queue), right behind the game's frame work submitted so far; the watcher stamps the time the GPU gets there. Signal is a queue call that does not wait for the GPU, so
    // the game's thread is not held. The interval the schedule steps by (ri) stays on the CPU times: it is a mean, the jitter averages out.
    void AppPresent(LONGLONG t)
    {
        if (cap)
            return;             // nothing is scheduled
        std::lock_guard<std::mutex> sg(sigMu);
        uint64_t v = 0;
        {
            std::lock_guard<std::mutex> l(mu);
            if (cfg.mode == PaceMode::Burst || cfg.mode == PaceMode::Off)
                return;                 // no schedule: no stamps (they would only pile up unused)
            if (lastStamp)
                ri.Observe(static_cast<double>(t - lastStamp) * 1000.0 / Freq());
            lastStamp = t;
            ++stampsSeen;
            ++g_schedStamps;
            if (sched)
            {
                if (cfg.gpuStamps && stampFence && watcher.joinable())
                    v = ++stampValue;
                stamps.push_back({ t, v });
                if (stamps.size() > 8)
                    stamps.pop_front();
            }
            else
                stamps.clear();
        }
        if (v)
        {
            stampQueue->Signal(stampFence, v);
            {
                std::lock_guard<std::mutex> wl(wm);
                signalled = v;
            }
            wcv.notify_one();
        }
    }

    size_t MaxDepth() const { return maxDepth; }
    unsigned FullWaits() const { return fullWaits; }

    SinkSwapChain** owner = nullptr;    // the factory's pointer to this sink, cleared when it goes (under g_linkMu)
    // Streamline's proxy of the real chain when it was made through Streamline's factory (sl_unwrap.h): released with the sink
    void KeepSlProxy(IUnknown* p) { slProxy = p; }
    IUnknown* slProxy = nullptr;

    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG n = --rc;
        if (!n)
        {
            {
                std::lock_guard<std::mutex> g(g_linkMu);   // a SinkFactory::SetBurst in flight finishes first
                if (owner && *owner == this)
                    *owner = nullptr;
            }
            {
                std::lock_guard<std::mutex> l(mu);
                stop = true;
            }
            cvItem.notify_all();
            cvSpace.notify_all();
            cvGpu.notify_all();
            if (worker.joinable())
                worker.join();
            {
                std::lock_guard<std::mutex> wl(wm);
                wQuit = true;
            }
            wcv.notify_all();
            if (watchEvent)
                SetEvent(watchEvent);
            if (watcher.joinable())
                watcher.join();
            bool watchEventSafe = true;
            if (stampFence)
            {
                // a registration the watcher left (SetEventOnCompletion) must not signal a closed handle: let the GPU reach the last value (bounded)
                const LONGLONG dl = Now() + static_cast<LONGLONG>(Freq() / 10);
                while (stampFence->GetCompletedValue() < stampValue && Now() < dl)
                    Sleep(1);
                const UINT64 cv = stampFence->GetCompletedValue();
                watchEventSafe = cv >= stampValue || cv == UINT64_MAX;      // (device removed: nothing will signal)
            }
            g_depthStat = maxDepth;
            g_fullStat = fullWaits;
            if (cap && !WaitHeld(xcap::kClosingMs))
                for (UINT i = 0; i < kSlots; ++i)
                    if (held[i].f)
                        slot[i] = nullptr;      // the host still reads it: leaked, not freed under it
            ReleaseSlots();
            for (UINT i = 0; i < kSlots; ++i)
                if (alloc[i])
                    alloc[i]->Release();
            if (list)
                list->Release();
            if (fence)
                fence->Release();
            if (stampFence)
                stampFence->Release();
            if (watchEvent && watchEventSafe)
                CloseHandle(watchEvent);        // (else a registration is still pending on the GPU: the handle is leaked, not closed under it)
            if (stampQueue)
                stampQueue->Release();
            if (qheap)
                qheap->Release();
            if (qread)
                qread->Release();
            if (probe)
                probe->Release();
            if (fenceEvent)
                CloseHandle(fenceEvent);
            if (libEvent && !libEventPending)
                CloseHandle(libEvent);          // (else leaked, as watchEvent: a fence of the host's may still set it)
            if (alwaysSignaled)
                CloseHandle(alwaysSignaled);
            if (queue)
                queue->Release();
            if (dev)
                dev->Release();
            r->Release();
            if (slProxy)
                slProxy->Release();     // Streamline's proxy of r (sl_unwrap.h): after the chain under it
            delete this;
        }
        return n;
    }

    HRESULT Enqueue(UINT sync, UINT flags)
    {
        const LONGLONG arrived = Now();             // before any wait for room: the library's own pace, not ours
        std::unique_lock<std::mutex> l(mu);
        if (q.size() >= kMaxQueue)
        {
            ++fullWaits;
            blockedInBurst = true;
        }
        // The short slice while stalled (a stuck pacer must not cost the game three full bounds per Enqueue).
        const unsigned bound = waitbound::GameBound(stall.Stalled(), waitbound::kGpuWaitMs);
        if (!waitbound::WaitFor(l, cvSpace, bound, [&] { return stop || q.size() < kMaxQueue; }))
        {
            // The pacer does not release (a stuck present or copy): the frame is dropped, not queued. The library's buffer index goes on as
            // after a normal Enqueue (stable buffers: it takes its textures in turn, `in` must stay in step with it; the texture it draws
            // into next may then still be waiting in the queue, which shows as a glitch in the frame that was held up, in a stalled
            // episode only). Without stable buffers the slot is ours to hand out, and the next frame simply gets the same one.
            NoteStall("the queue had no room");
            if (stable)
                ++in;
            const HRESULT h0 = lastHr;
            lastHr = S_OK;
            return h0;
        }
        const bool direct = NoteRelease(sync, flags);
        if (!direct)
            Observe(arrived);
        if (static const bool trace3 = Collect() && EnvSet("SINK_TRACE3"); trace3)    // tests: when each frame of a burst arrives
            fprintf(stdout, "sink: arrive %.3f\n", static_cast<double>(arrived) * 1000.0 / Freq());
        Item item { sync, flags, stable ? static_cast<UINT>(in % appBuffers) : static_cast<UINT>(in % kSlots) };
        item.direct = direct;
        if (!direct && sched && burst > 1)
            Plan(arrived, item);
        q.push_back(item);
        ++in;
        maxDepth = (std::max)(maxDepth, q.size());
        const HRESULT h = lastHr;
        lastHr = S_OK;
        if (stable)
        {
            // The library draws the next frame into texture in % appBuffers as soon as this returns: the frame that held it last
            // (appBuffers frames back) must be out of the queue and its copy done on the GPU.
            cvItem.notify_one();
            // (bounded: the frame is queued already, so on a timeout the library goes on - at worst it draws over a texture still to be shown)
            if (!waitbound::WaitFor(l, cvSpace, bound, [&] { return stop || q.size() < appBuffers; }))
                NoteStall("the queue did not release the library's next texture");
            const UINT64 v = allocFence[in % appBuffers];
            l.unlock();
            if (v && fence->GetCompletedValue() < v)
            {
                if (!WaitFenceOn(v, bound, libEvent))
                {
                    l.lock();
                    NoteStall("the copy of the library's last texture");
                    l.unlock();
                }
            }
            l.lock();
        }
        lastReturn = Now();
        NoteGood();
        l.unlock();
        cvItem.notify_one();
        return h;           // a failed real Present is reported on the library's next one
    }

    HRESULT STDMETHODCALLTYPE Present(UINT si, UINT fl) override
    {
        scproxy::Log("SINK.Present", "sync %u flags 0x%x", si, fl);
        if (fl & DXGI_PRESENT_TEST)         // shows nothing: straight to the real chain, never queued (as the own generator does)
            return real()->Present(si, fl);
        return cap ? EnqueueCapture() : Enqueue(si, fl);
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT si, UINT fl, const DXGI_PRESENT_PARAMETERS* pp) override
    {
        scproxy::Log("SINK.Present1", "sync %u flags 0x%x", si, fl);
        if (fl & DXGI_PRESENT_TEST)
            return real()->Present1(si, fl, pp);
        return cap ? EnqueueCapture() : Enqueue(si, fl);
    }
    // Intel's library paces its presents on the real chain's frame-latency waitable object (it waits on it before the next frame): with
    // the real one, the library's pace follows OUR release times and the frames never come in a burst the pacer could space. This one
    // is always signaled; the only limit on the library is the room in the queue (Enqueue).
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
    {
        scproxy::Log("SINK.GetFrameLatencyWaitableObject");
        return alwaysSignaled;
    }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
    {
        std::lock_guard<std::mutex> l(mu);
        return static_cast<UINT>(in % appBuffers);
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT b, REFIID id, void** s) override
    {
        std::lock_guard<std::mutex> l(mu);
        if (capDead != S_OK)
            return capDead;         // a library that asks per frame must not draw over what the host holds
        const UINT a = stable && b < appBuffers ? b : static_cast<UINT>(in % kSlots);
        if (cap && a == static_cast<UINT>(in % Ring()) && !held[a].Done())
            return DXGI_ERROR_INVALID_CALL;     // the texture to draw into next is still the host's (a chain being destroyed)
        scproxy::Log("SINK.GetBuffer", "asked %u, frame %llu -> slot %u", b, in, a);
        return slot[a]->QueryInterface(id, s);
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT c, UINT w, UINT h, DXGI_FORMAT f, UINT fl) override
    {
        scproxy::Log("SINK.ResizeBuffers", "count %u %ux%u", c, w, h);
        if (!Drain())
        {
            // The pacer is still on a frame (a stuck copy or present): the slots stay as they are, nothing is freed under it.
            if (g_log)
                g_log("sink: ResizeBuffers refused - the frame queue did not drain within %u ms (a stuck copy or present)", waitbound::kIdleWaitMs);
            return E_FAIL;
        }
        if (cap && !WaitHeld(xcap::g_giveUpMs))
        {
            if (xcap::g_log)
                xcap::g_log("capture: ResizeBuffers refused - the host still holds a texture");
            return E_FAIL;
        }
        std::lock_guard<std::mutex> l(mu);
        ReleaseSlots();
        const HRESULT hr = r->ResizeBuffers(c, w, h, f, fl);
        in = presented = 0;             // the real chain starts again at buffer 0
        ResetSchedule();
        ResetBurstState();
        if (SUCCEEDED(hr) && !MakeSlots())
            return E_FAIL;
        return hr;
    }
};

class SinkFactory final : public scproxy::LogFactory
{
    SinkSwapChain* last = nullptr;
    const bool stable;
    PaceCfg pace;           // under g_linkMu: the pacing mode (SetPace), applied to every chain made
    uint32_t burst = 1;     // under g_linkMu: the frames per application frame set last, so a chain made later starts with it
    ID3D12CommandQueue* stampQueue = nullptr;   // under g_linkMu: the application's queue for the GPU stamps (AddRef'd), applied to chains made later

public:
    // stableBuffers: for a library that takes its buffers once (DLSS-G through Streamline), see SinkSwapChain
    explicit SinkFactory(IDXGIFactory4* real, bool stableBuffers = false) : scproxy::LogFactory(real), stable(stableBuffers) {}
    ~SinkFactory() override
    {
        ID3D12CommandQueue* sq = nullptr;
        {
            std::lock_guard<std::mutex> g(g_linkMu);
            if (last)
                last->owner = nullptr;
            sq = stampQueue;
            stampQueue = nullptr;
        }
        if (sq)
            sq->Release();      // outside the lock: a Release can run driver code
    }

    // The application's command queue (the host's, as given to InitFromDesc - not the library's own present queue): the sink signals its
    // GPU stamp fence on it. Set before the chain is made; applies to chains made later (like SetPace). Null or another device: CPU stamps.
    void SetStampQueue(ID3D12CommandQueue* q)
    {
        if (q)
            q->AddRef();
        ID3D12CommandQueue* old = nullptr;
        {
            std::lock_guard<std::mutex> g(g_linkMu);
            old = stampQueue;
            stampQueue = q;
        }
        if (old)
            old->Release();     // outside the lock
    }

    // The sink the library was given; null once the library let go of it. Test use only (no lock): use SetBurst.
    SinkSwapChain* Sink() const { return last; }
    bool HasSink()
    {
        std::lock_guard<std::mutex> g(g_linkMu);
        return last != nullptr;
    }

    // The pacing mode for the chains made from now on (and the current one): see the top of this file
    void SetPace(const PaceCfg& c)
    {
        std::lock_guard<std::mutex> g(g_linkMu);
        pace = c;
        if (last)
            last->SetPace(c);
    }
    // The game's Present call (QPC), for schedule mode
    void AppPresent(LONGLONG t)
    {
        std::lock_guard<std::mutex> g(g_linkMu);
        if (last)
            last->AppPresent(t);
    }

    // Capture mode: the current chain's feed (null: none, or not a capture chain), and the end of its host calls
    std::shared_ptr<xcap::Feed> CaptureFeed()
    {
        std::lock_guard<std::mutex> g(g_linkMu);
        return last ? last->CaptureFeed() : nullptr;
    }
    void CaptureAbort()
    {
        SinkSwapChain* s = nullptr;
        {
            std::lock_guard<std::mutex> g(g_linkMu);
            if (last && last->TryAddRef())
                s = last;
        }
        if (!s)
            return;
        s->CaptureAbort();              // outside the lock: it may wait for the host's callback
        s->Release();
    }

    // Frames per application frame for the current sink, if there is one (safe against the library releasing it meanwhile).
    void SetBurst(uint32_t count)
    {
        std::lock_guard<std::mutex> g(g_linkMu);
        burst = count ? count : 1;
        if (last)
            last->SetBurst(burst);
    }

    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* d, HWND w, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                                     IDXGIOutput* o, IDXGISwapChain1** s) override
    {
        scproxy::Log("SINK.CreateSwapChainForHwnd", "%u buffers", desc ? desc->BufferCount : 0);
        IDXGISwapChain1* real1 = nullptr;
        const HRESULT h = r->CreateSwapChainForHwnd(d, w, desc, fs, o, &real1);
        if (FAILED(h) || !real1)
        {
            *s = real1;
            return h;
        }
        IDXGISwapChain4* real4 = nullptr;
        if (FAILED(real1->QueryInterface(IID_PPV_ARGS(&real4))))
        {
            *s = real1;
            return h;
        }
        real1->Release();
        // Made through a factory Streamline wraps (the game's own sl.interposer): the pacer thread presents on the chain under Streamline's
        // proxy, so its present hook only runs for the game's Present (sl_unwrap.h); the proxy goes with the sink
        IUnknown* slProxy = nullptr;
        IDXGISwapChain4* proxyChain = real4;
        const bool unwrapped = slunwrap::Unwrap(real4, &slProxy);
        if (unwrapped && g_log)
            g_log("sink: chain made through Streamline's factory - the pacer presents on the chain under its proxy (%p -> %p)", static_cast<void*>(proxyChain),
                  static_cast<void*>(real4));
        ID3D12CommandQueue* sq = nullptr;
        {
            std::lock_guard<std::mutex> g(g_linkMu);
            sq = stampQueue;
            if (sq)
                sq->AddRef();
        }
        auto* sink = new SinkSwapChain(real4, desc->BufferCount, d, stable, sq);
        sink->KeepSlProxy(slProxy);
        if (g_log && sink->Ok())
            g_log("sink: chain made on library queue %p; GPU stamps on the application queue %p (%s)", static_cast<void*>(sink->LibraryQueue()), static_cast<void*>(sq),
                  !sq ? "none given: CPU stamps" : !sink->StampQueue() ? "not on the sink's device: CPU stamps" : sink->StampQueue() == sink->LibraryQueue() ? "the same queue" : "a different queue");
        if (sq)
            sq->Release();
        if (!sink->Ok())
        {
            scproxy::Log("SINK.unusable", "not a D3D12 queue or no staging textures - the real chain as it is");
            sink->Release();            // releases real4 too; take a fresh reference to hand over
            return r->CreateSwapChainForHwnd(d, w, desc, fs, o, s);
        }
        {
            std::lock_guard<std::mutex> g(g_linkMu);
            if (last)
                last->owner = nullptr;
            last = sink;
            sink->owner = &last;
            sink->SetPace(pace);
            sink->SetBurst(burst);      // a chain made after a SetBurst (a re-created chain) starts with the current burst
        }
        *s = sink;
        return h;
    }
};
} // namespace xsink
