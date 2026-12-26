// capture.h - the parts of the sink's capture mode (include/f5low_capture.h) that are not the sink itself: the callback registration,
// the counters and the Feed, which says which of the host's Present calls a frame of the library belongs to.
//
// The library presents on a schedule of its own (DLSS-G falls a batch behind the host when its Presents are slow), so arrival times say
// nothing. Instead the host-side wrapper of the chain opens a batch before it calls the library's Present, gets the batch's size from
// the library, and does not return before that many frames have reached the sink: a frame can then only belong to the open batch.
//
// Out of step: a batch that brought another number of frames than the library said (or whose size it never said) may be a late library
// or one that really made fewer - the two cannot be told apart. The next batch is therefore "stale": every frame in it is UNKNOWN and
// names no source frame, and its Present waits until the missing frames have come as well, or nothing has come for g_batchMs. With its
// own count (or more) in, the sink is in step again; with fewer, the batch after it is stale too. The batch after generation went on or
// off or the count changed (Changed) is stale the same way. Two cases are left where one batch's frames can be credited to the next:
// a library that stands still for more than g_batchMs in two Presents in a row; and one that, with no such change, presents more than
// it said and the extra ones only after its Present and End have returned, once the next batch is open.
#pragma once
#include "../../include/f5low_capture.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

namespace xcap
{
inline void (*g_log)(const char* fmt, ...) = nullptr;

// Bounds (ms); the test shortens them
inline unsigned g_waitMs = 2000;        // a wait for the host is counted as a timeout
inline unsigned g_giveUpMs = 10000;     // ... and at this one the chain gives up (no deadlock, nothing overwritten behind the host's back)
inline constexpr unsigned kClosingMs = 500;     // the context is being destroyed: what the host still holds is waited for this long
inline unsigned g_batchMs = 50;         // fewer frames than announced: how long the batch is waited for. Short: DLSS-G resets after 100 ms
inline unsigned g_succMs = 1000;        // how long a frame waits to learn what it is

struct Counters
{
    std::atomic<uint64_t> presented { 0 }, delivered { 0 }, lost { 0 }, timeouts { 0 }, deviceRemoved { 0 }, unknown { 0 }, mismatches { 0 };
};
inline Counters g_n;

// ---- the callback ------------------------------------------------------------------------------------------
struct Reg
{
    F5LowCaptureCallback fn = nullptr;
    void* user = nullptr;
    bool live = true;       // under g_mu
    int active = 0;         // calls in progress, under g_mu
};
inline std::mutex g_mu;
inline std::condition_variable g_cv;
inline std::shared_ptr<Reg> g_reg;
inline std::vector<std::shared_ptr<Reg>> g_retired;     // cleared or replaced with a call still in progress, under g_mu
inline thread_local bool t_inCallback = false;

inline std::shared_ptr<Reg> Current()
{
    std::lock_guard<std::mutex> l(g_mu);
    return g_reg;
}

inline int32_t Set(F5LowCaptureCallback fn, void* user)
{
    std::unique_lock<std::mutex> l(g_mu);
    if (g_reg)
    {
        g_reg->live = false;
        g_retired.push_back(std::move(g_reg));
    }
    g_reg = nullptr;
    if (fn)
    {
        g_reg = std::make_shared<Reg>();
        g_reg->fn = fn;
        g_reg->user = user;
    }
    // every Set waits for every retired call, not only for the one it retired: after OK the host frees what its callbacks use
    const auto done = [] {
        std::erase_if(g_retired, [](const std::shared_ptr<Reg>& r) { return !r->active; });
        return g_retired.empty();
    };
    if (!done() && !t_inCallback && !g_cv.wait_for(l, std::chrono::seconds(2), done))
        return F5LOW_CAPTURE_STILL_RUNNING;
    return F5LOW_CAPTURE_OK;
}

// f5lowCaptureSet: null or a null callback clears. A host built against a longer struct is accepted.
inline int32_t SetInfo(const F5LowCaptureInfo* info)
{
    if (info && (info->apiVersion != F5LOW_CAPTURE_API_VERSION || info->structSize < sizeof(F5LowCaptureInfo)))
        return F5LOW_CAPTURE_ERROR_ARGUMENT;
    return Set(info ? info->callback : nullptr, info ? info->user : nullptr);
}

// False: the registration is dead, nothing was called. No lock is held during the call.
inline bool Call(Reg& r, const F5LowCaptureFrame& f, F5LowCaptureRelease& rel)
{
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (!r.live)
            return false;
        ++r.active;
    }
    t_inCallback = true;
    try
    {
        r.fn(r.user, &f, &rel);
    }
    catch (...)
    {
        if (g_log)
            g_log("capture: the host's callback threw");
    }
    t_inCallback = false;
    std::lock_guard<std::mutex> l(g_mu);
    --r.active;
    g_cv.notify_all();
    return true;
}

// The XeFG id of the frame about to be presented: SetPresentId's. Frame constants may already be the next frame's, so their id counts
// only for a host that never calls SetPresentId.
struct SourceId
{
    std::atomic<uint64_t> presented { F5LOW_CAPTURE_NO_FRAME }, tagged { F5LOW_CAPTURE_NO_FRAME };
    void Presented(uint64_t i) { presented = i; }
    void Tagged(uint64_t i) { tagged = i; }
    uint64_t Get() const
    {
        const uint64_t p = presented.load();
        return p != F5LOW_CAPTURE_NO_FRAME ? p : tagged.load();
    }
};

// As much as the host's struct holds (its structSize, which is left as it is)
inline int32_t GetStats(F5LowCaptureStats* stats)
{
    if (!stats || stats->structSize < offsetof(F5LowCaptureStats, presented))
        return F5LOW_CAPTURE_ERROR_ARGUMENT;
    const Counters& n = g_n;
    const F5LowCaptureStats all { stats->structSize, 0,           n.presented.load(), n.delivered.load(), n.lost.load(),
                                  n.timeouts.load(), n.deviceRemoved.load(), n.unknown.load(), n.mismatches.load() };
    memcpy(stats, &all, stats->structSize < sizeof(all) ? stats->structSize : sizeof(all));
    return F5LOW_CAPTURE_OK;
}

// ---- which source frame ------------------------------------------------------------------------------------
struct Batch
{
    uint64_t present = 0, frame = F5LOW_CAPTURE_NO_FRAME;
    uint32_t count = 0, arrived = 0;        // under Feed::m
    uint32_t owed = 0, ended = 0;           // stale: frames of earlier batches that may still come first; `arrived` when End returned
    bool closed = false;
    bool stale = false;                     // out of step: whose its frames are is not known
    bool quiet = false;                     // stale after a change: more than announced may come, waited for until nothing does
    bool resynced = false;                  // stale, and nothing is left to come (as far as End could see)
};

struct Tag
{
    std::shared_ptr<Batch> batch;
    uint32_t pos = 0;
};

class Feed
{
    std::mutex m;
    std::condition_variable cv;
    std::shared_ptr<Batch> open;
    uint64_t presents = 0;
    bool aborted = false;
    bool changed = false;

public:
    std::atomic<int> blocked { 0 };     // the library's Present is waiting for the host inside the sink: not the library's lateness

    // The library was told to generate or not, or another number of frames: what it does in the next Present need not be what it
    // says yet, and late frames of the one before would pass as part of it. That batch is stale.
    void Changed()
    {
        std::lock_guard<std::mutex> l(m);
        changed = true;
    }

    // Host thread, before the library's Present. count 0: known only afterwards (End).
    void Begin(uint64_t frame, uint32_t count = 0)
    {
        std::lock_guard<std::mutex> l(m);
        const std::shared_ptr<Batch> prev = std::move(open);
        open = std::make_shared<Batch>();
        if (prev)
        {
            // (frames that came between End and here are counted: a late batch that is complete by now leaves nothing open)
            const uint32_t want = prev->count + prev->owed;
            if (!prev->count || (prev->resynced ? prev->arrived != prev->ended : prev->arrived != want))
            {
                open->stale = true;
                open->owed = !prev->count ? prev->owed : want > prev->arrived ? want - prev->arrived : 0;
            }
            if (changed)
                open->stale = open->quiet = true;
        }
        changed = false;
        open->present = ++presents;
        open->frame = frame;
        open->count = count;
    }

    // Host thread, after the library's Present: waits (no progress for g_batchMs at most) until the batch is complete.
    void End(uint32_t count = 0)
    {
        std::unique_lock<std::mutex> l(m);
        if (!open)
            return;
        const std::shared_ptr<Batch> b = open;
        if (count)
            b->count = count;
        cv.notify_all();
        const uint32_t want = b->count + b->owed;
        uint32_t seen = b->arrived;
        auto last = std::chrono::steady_clock::now();
        // a stale batch with nothing known to be owed (or after a change) ends only on the quiet
        while (!aborted && b->count && (b->arrived < want || (b->stale && (!b->owed || b->quiet))))
        {
            cv.wait_for(l, std::chrono::milliseconds(10));
            const auto now = std::chrono::steady_clock::now();
            if (b->arrived != seen || blocked.load())
                seen = b->arrived, last = now;
            else if (now - last >= std::chrono::milliseconds(g_batchMs))
                break;
        }
        b->closed = true;
        b->resynced = b->stale && b->count && b->arrived >= b->count;
        b->ended = b->arrived;
        if (!aborted && b->count && b->arrived != b->count && !(b->owed && b->arrived == want))
        {
            ++g_n.mismatches;
            if (g_log && g_n.mismatches < 20)
                g_log("capture: present %llu: the library said %u frames and made %u", static_cast<unsigned long long>(b->present), b->count, b->arrived);
        }
        cv.notify_all();
    }

    // The library's Present, as its frame enters the sink's queue
    Tag Arrive()
    {
        std::lock_guard<std::mutex> l(m);
        if (!open)
            return {};
        ++open->arrived;
        cv.notify_all();
        return { open, open->arrived };
    }

    // Sink thread: fills kind / index / count / source*. A frame is called generated only once a later frame of its batch exists (the
    // source frame is the last), so a batch that comes out short never passes its source frame off as a generated one.
    void Resolve(const Tag& t, F5LowCaptureFrame& f)
    {
        f.kind = F5LOW_CAPTURE_FRAME_UNKNOWN;
        f.index = f.count = 0;
        f.sourcePresent = 0;
        f.sourceFrame = F5LOW_CAPTURE_NO_FRAME;
        if (!t.batch)
            return;
        Batch& b = *t.batch;
        std::unique_lock<std::mutex> l(m);
        if (b.stale)
            return;
        cv.wait_for(l, std::chrono::milliseconds(g_succMs),
                    [&] { return aborted || b.closed || (b.count && (t.pos >= b.count || b.arrived > t.pos)); });
        if (b.count && t.pos > b.count)
            return;         // more frames than the library said: whose is this one?
        f.sourcePresent = b.present;
        f.sourceFrame = b.frame;
        if (!b.count || (t.pos < b.count && b.arrived <= t.pos))
            return;
        f.index = t.pos;
        f.count = b.count;
        f.kind = t.pos == b.count ? F5LOW_CAPTURE_FRAME_SOURCE : F5LOW_CAPTURE_FRAME_GENERATED;
    }

    void Abort()
    {
        std::lock_guard<std::mutex> l(m);
        aborted = true;
        cv.notify_all();
    }
};
} // namespace xcap
