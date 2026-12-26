// The present sink's capture mode (include/f5low_capture.h, src/sink/).
//
//   capture_sink_test.exe             host part, in CI: the real sink on a WARP device and a hidden window, a fake library that
//                                     paints each frame with its number and presents it. Order, batch position, texture reuse with
//                                     a slow host, a host that never releases, clearing the callback, destroy and resize in flight.
//   capture_sink_test.exe --gpu <f5low.dll> <libxell.dll> <generated> <correct|zero> [frames]
//                                     a moving bar through a real generator (F5LOW_GENERATOR=intel|dlssg, the player's own vendor
//                                     DLLs: XEFG_CUDA_INTEL_LIBRARY / F5LOW_STREAMLINE_DIR), motion vectors right or all zero,
//                                     flat depth. Every frame handed over must be in order, further along than the one before and
//                                     between the two source frames it belongs to, with its bar within 1 px of where its batch
//                                     position says (at the bar's turns: reported only). The interpolation itself is the library's:
//                                     a position beyond 1 px fails the run even when the sink did right.
//                                     Hidden window; DLSS-G needs CAPTURE_FRONT=1 (or child): it takes the foreground.
//                                     CAPTURE_FPS=n: that source frame rate instead of flat out. CAPTURE_DEBUG=1 (host part):
//                                     debug layer, its errors fail the test.
//
// Exit code 0: all checks passed.
#include "../src/sink/sink.h"
#include "../src/generators/dlssg.h"

#include <xefg_swapchain.h>
#include <xefg_swapchain_d3d12.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

static int g_fail = 0;
#define CHECK(c)                                          \
    do                                                    \
    {                                                     \
        if (!(c))                                         \
        {                                                 \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_fail;                                     \
        }                                                 \
    } while (0)

static ID3D12Device* g_dev;
static IDXGIFactory4* g_fac;

static ID3D12CommandQueue* Queue()
{
    D3D12_COMMAND_QUEUE_DESC qd { D3D12_COMMAND_LIST_TYPE_DIRECT };
    ID3D12CommandQueue* q = nullptr;
    g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    return q;
}

// A queue with a ring of command lists and a fence: Record, then the fence value of that work
struct Gpu
{
    static constexpr int kRing = 16;
    ID3D12CommandQueue* q = Queue();
    ID3D12CommandAllocator* al[kRing] {};
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 v = 0, at[kRing] {};
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    int i = 0;
    Gpu()
    {
        for (auto& a : al)
            g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[0], nullptr, IID_PPV_ARGS(&cl));
        cl->Close();
        g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    }
    void Wait(UINT64 value)
    {
        if (fence->GetCompletedValue() >= value)
            return;
        fence->SetEventOnCompletion(value, ev);
        WaitForSingleObject(ev, 10000);
    }
    ID3D12GraphicsCommandList* Begin()
    {
        i = (i + 1) % kRing;
        Wait(at[i]);
        al[i]->Reset();
        cl->Reset(al[i], nullptr);
        return cl;
    }
    UINT64 Submit()
    {
        cl->Close();
        ID3D12CommandList* l[] = { cl };
        q->ExecuteCommandLists(1, l);
        q->Signal(fence, ++v);
        at[i] = v;
        return v;
    }
    void Idle()
    {
        q->Signal(fence, ++v);
        Wait(v);
    }
};

static void Transition(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    D3D12_RESOURCE_BARRIER br {};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b };
    cl->ResourceBarrier(1, &br);
}

static ID3D12Resource* Readback(UINT64 bytes)
{
    D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_READBACK };
    D3D12_RESOURCE_DESC rd {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r));
    return r;
}

// Row `row` of `tex` (state COMMON, left in it) into `buf` at `offset`
static void CopyRow(ID3D12GraphicsCommandList* cl, ID3D12Resource* tex, UINT row, ID3D12Resource* buf, UINT64 offset, UINT pitch)
{
    const D3D12_RESOURCE_DESC d = tex->GetDesc();
    Transition(cl, tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst { buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, src { tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    dst.PlacedFootprint = { offset, { d.Format, static_cast<UINT>(d.Width), 1, 1, pitch } };
    const D3D12_BOX box { 0, row, 0, static_cast<UINT>(d.Width), row + 1, 1 };
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    Transition(cl, tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
}

// Clears `rect` (null: all) of `tex` through a one-off render target view
static void Clear(ID3D12GraphicsCommandList* cl, ID3D12DescriptorHeap* rtv, ID3D12Resource* tex, const float* colour, const D3D12_RECT* rect)
{
    const D3D12_CPU_DESCRIPTOR_HANDLE h = rtv->GetCPUDescriptorHandleForHeapStart();
    g_dev->CreateRenderTargetView(tex, nullptr, h);
    cl->ClearRenderTargetView(h, colour, rect ? 1 : 0, rect);
}

static ID3D12DescriptorHeap* RtvHeap()
{
    D3D12_DESCRIPTOR_HEAP_DESC d { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 };
    ID3D12DescriptorHeap* h = nullptr;
    g_dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&h));
    return h;
}

static HWND HiddenWindow()
{
    WNDCLASSA wc {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "capture_sink_test";
    RegisterClassA(&wc);
    return CreateWindowA("capture_sink_test", "capture_sink_test", WS_OVERLAPPEDWINDOW, 0, 0, 960, 540, nullptr, nullptr, wc.hInstance, nullptr);
}

// ---- host part ------------------------------------------------------------------------------------------------------------------
namespace host
{
constexpr UINT kW = 64, kH = 16, kBuffers = 3, kRows = 1024, kPitch = 256;

struct Seen
{
    F5LowCaptureFrame f;
};

// The host: copies each frame's first row on a queue of its own, behind `gate` when one is set, and releases it with that copy
struct Host
{
    Gpu gpu;
    ID3D12Resource* rows = Readback(static_cast<UINT64>(kRows) * kPitch);
    ID3D12Fence* gate = nullptr;    // the copies wait for gate >= 1
    bool never = false;             // the release fence is never reached
    std::mutex m;
    std::vector<Seen> seen;
    std::function<void()> inside;

    static void __cdecl Callback(void* user, const F5LowCaptureFrame* f, F5LowCaptureRelease* r)
    {
        Host& h = *static_cast<Host*>(user);
        size_t n;
        {
            std::lock_guard<std::mutex> l(h.m);
            n = h.seen.size();
            h.seen.push_back({ *f });
        }
        h.gpu.q->Wait(f->readyFence, f->readyValue);
        if (h.gate)
            h.gpu.q->Wait(h.gate, 1);
        CopyRow(h.gpu.Begin(), f->texture, 0, h.rows, n * kPitch, kPitch);
        r->fence = h.gpu.fence;
        r->value = h.gpu.Submit() + (h.never ? 1000000 : 0);
        if (h.inside)
            h.inside();
    }
    size_t Count()
    {
        std::lock_guard<std::mutex> l(m);
        return seen.size();
    }
    // The number the library painted into the frame the host got as its n-th
    int Painted(size_t n)
    {
        gpu.Idle();
        uint8_t* p = nullptr;
        const D3D12_RANGE rr { n * kPitch, n * kPitch + 4 };
        rows->Map(0, &rr, reinterpret_cast<void**>(&p));
        const int v = p[n * kPitch] | (p[n * kPitch + 1] << 8);
        rows->Unmap(0, nullptr);
        return v;
    }
};

// The library and the host-side wrapper's bracket around its Present
struct Library
{
    Gpu gpu;
    xsink::SinkFactory* fac = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    IDXGISwapChain3* sc = nullptr;
    ID3D12DescriptorHeap* rtv = RtvHeap();
    std::vector<ID3D12Resource*> taken;     // stable buffers: taken once
    const bool stable;
    int painted = 0;

    Library(HWND wnd, bool stableBuffers) : stable(stableBuffers)
    {
        fac = new xsink::SinkFactory(g_fac, stable);
        DXGI_SWAP_CHAIN_DESC1 d {};
        d.Width = kW;
        d.Height = kH;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = kBuffers;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        CHECK(SUCCEEDED(fac->CreateSwapChainForHwnd(gpu.q, wnd, &d, nullptr, nullptr, &sc1)) && sc1);
        CHECK(SUCCEEDED(sc1->QueryInterface(IID_PPV_ARGS(&sc))));
        Take();
    }
    void Take()
    {
        if (!stable)
            return;
        taken.resize(kBuffers);
        for (UINT i = 0; i < kBuffers; ++i)
            sc->GetBuffer(i, IID_PPV_ARGS(&taken[i]));
    }
    void Drop()
    {
        gpu.Idle();     // as any app does before letting go of a swap chain
        for (ID3D12Resource* r : taken)
            r->Release();
        taken.clear();
    }
    HRESULT One()
    {
        const UINT i = sc->GetCurrentBackBufferIndex();
        ID3D12Resource* bb = nullptr;
        if (stable)
            (bb = taken[i])->AddRef();
        else if (const HRESULT h = sc->GetBuffer(i, IID_PPV_ARGS(&bb)); FAILED(h))
            return h;
        ++painted;
        const float c[4] = { (painted & 255) / 255.0f, (painted >> 8) / 255.0f, 0, 1 };
        ID3D12GraphicsCommandList* cl = gpu.Begin();
        Transition(cl, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Clear(cl, rtv, bb, c, nullptr);
        Transition(cl, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        gpu.Submit();
        bb->Release();
        return sc->Present(0, 0);
    }
    // One source frame: a batch of `n`, of which `said` are announced
    HRESULT Batch(uint64_t id, uint32_t n, uint32_t said)
    {
        const std::shared_ptr<xcap::Feed> feed = fac->CaptureFeed();
        if (feed)
            feed->Begin(id, said);
        HRESULT h = S_OK;
        for (uint32_t i = 0; i < n && SUCCEEDED(h); ++i)
            h = One();
        if (feed)
            feed->End();
        return h;
    }
    // One source frame as intel.h's StampChain brackets it: the count is known only when the library's Present has returned
    // otherThread: the library presents on a thread of its own, beside the host's End
    HRESULT Intel(uint64_t id, uint32_t n, bool otherThread = false)
    {
        const std::shared_ptr<xcap::Feed> feed = fac->CaptureFeed();
        if (feed)
            feed->Begin(id);
        HRESULT h = S_OK;
        const auto presents = [&] {
            for (uint32_t i = 0; i < n && SUCCEEDED(h); ++i)
                h = One();
        };
        if (!otherThread)
        {
            presents();
            if (feed)
                feed->End(SUCCEEDED(h) ? n : 0);
            return h;
        }
        std::thread library(presents);
        if (feed)
            feed->End(n);
        library.join();
        return h;
    }
    ~Library()
    {
        Drop();
        if (sc)
            sc->Release();
        if (sc1)
            sc1->Release();
        fac->Release();
    }
};

static void WaitCount(Host& h, size_t n)
{
    for (int i = 0; i < 2000 && h.Count() < n; ++i)
        Sleep(1);
}

static void Order(HWND wnd, bool stable, bool slow)
{
    Host h;
    ID3D12Fence* gate = nullptr;
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate));
    std::thread opener;
    CHECK(xcap::Set(Host::Callback, &h) == 0);
    const uint64_t timeouts = xcap::g_n.timeouts, lost = xcap::g_n.lost;
    constexpr uint32_t kFrames = 30, kBatch = 4;
    {
        Library lib(wnd, stable);
        if (slow)
        {
            h.gate = gate;      // nothing is released for 600 ms: the library has to stand still, not overwrite
            opener = std::thread([&] {
                Sleep(300);
                const size_t blockedAt = h.Count();
                Sleep(300);
                CHECK(h.Count() == blockedAt && blockedAt <= (stable ? kBuffers : 12u));
                gate->Signal(1);
            });
        }
        const ULONGLONG t0 = GetTickCount64();
        for (uint32_t i = 0; i < kFrames; ++i)
            CHECK(SUCCEEDED(lib.Batch(100 + i, kBatch, kBatch)));
        CHECK(!slow || GetTickCount64() - t0 >= 500);
        WaitCount(h, kFrames * kBatch);
        if (opener.joinable())
            opener.join();
        UINT presents = 0;
        CHECK(SUCCEEDED(lib.sc->GetLastPresentCount(&presents)) && presents == kFrames * kBatch);
    }
    CHECK(h.seen.size() == kFrames * kBatch);
    for (size_t n = 0; n < h.seen.size(); ++n)
    {
        const F5LowCaptureFrame& f = h.seen[n].f;
        const uint32_t j = static_cast<uint32_t>(n % kBatch) + 1;
        CHECK(f.sequence == n + 1 && f.sourcePresent == n / kBatch + 1 && f.sourceFrame == 100 + n / kBatch);
        CHECK(f.index == j && f.count == kBatch && f.kind == (j == kBatch ? F5LOW_CAPTURE_FRAME_SOURCE : F5LOW_CAPTURE_FRAME_GENERATED));
        CHECK(f.width == kW && f.height == kH && f.state == D3D12_RESOURCE_STATE_COMMON && f.maxHeld == (stable ? kBuffers - 2 : 12u - 1 - kBatch));
        CHECK(h.Painted(n) == static_cast<int>(n + 1));
        if (g_fail)
            break;
    }
    CHECK(xcap::g_n.lost == lost);
    CHECK(slow ? true : xcap::g_n.timeouts == timeouts);
    xcap::Set(nullptr, nullptr);
    gate->Release();
}

static void Kinds(HWND wnd)
{
    Host h;
    xcap::Set(Host::Callback, &h);
    const uint64_t mismatches = xcap::g_n.mismatches;
    {
        Library lib(wnd, false);
        lib.One();                  // no batch open: unknown
        lib.Batch(7, 1, 1);         // generation off: the source frame alone
        lib.Batch(8, 2, 4);         // two frames short: the last one must not pass as a generated frame
        lib.Batch(9, 3, 2);         // whose are these? all unknown
        lib.Batch(10, 2, 2);        // in step again
        lib.Batch(11, 1, 0);        // the library cannot say how many: unknown, and the batch after it too
        lib.Batch(12, 2, 2);
        lib.Batch(13, 2, 2);
        WaitCount(h, 14);
    }
    CHECK(h.seen.size() == 14);
    if (h.seen.size() == 14)
    {
        const auto k = [&](int i) { return h.seen[i].f.kind; };
        const auto none = [&](int i) {
            const F5LowCaptureFrame& f = h.seen[i].f;
            return f.kind == F5LOW_CAPTURE_FRAME_UNKNOWN && !f.sourcePresent && f.sourceFrame == F5LOW_CAPTURE_NO_FRAME && !f.index && !f.count;
        };
        CHECK(none(0));
        CHECK(k(1) == F5LOW_CAPTURE_FRAME_SOURCE && h.seen[1].f.count == 1 && h.seen[1].f.sourceFrame == 7);
        CHECK(k(2) == F5LOW_CAPTURE_FRAME_GENERATED && h.seen[2].f.index == 1);
        CHECK(k(3) == F5LOW_CAPTURE_FRAME_UNKNOWN && h.seen[3].f.sourceFrame == 8);
        CHECK(none(4) && none(5) && none(6));
        CHECK(k(7) == F5LOW_CAPTURE_FRAME_GENERATED && k(8) == F5LOW_CAPTURE_FRAME_SOURCE && h.seen[8].f.sourceFrame == 10);
        CHECK(k(9) == F5LOW_CAPTURE_FRAME_UNKNOWN && h.seen[9].f.sourceFrame == 11);
        CHECK(none(10) && none(11));
        CHECK(k(13) == F5LOW_CAPTURE_FRAME_SOURCE && h.seen[13].f.sourceFrame == 13);
    }
    CHECK(xcap::g_n.mismatches == mismatches + 2);
    xcap::Set(nullptr, nullptr);
}

// Frame i the host got belongs to source frame `frame`, at `index` of `count`
static bool Is(const Host& h, size_t i, uint64_t frame, uint32_t index, uint32_t count)
{
    const F5LowCaptureFrame& f = h.seen[i].f;
    return f.sourceFrame == frame && f.index == index && f.count == count &&
           f.kind == (index == count ? F5LOW_CAPTURE_FRAME_SOURCE : F5LOW_CAPTURE_FRAME_GENERATED);
}
// ... or to none that can be named
static bool IsNobody(const Host& h, size_t i)
{
    const F5LowCaptureFrame& f = h.seen[i].f;
    return f.kind == F5LOW_CAPTURE_FRAME_UNKNOWN && f.sourceFrame == F5LOW_CAPTURE_NO_FRAME && !f.sourcePresent && !f.index && !f.count;
}

// A library that is late: its frames are never credited to another source frame
static void Late(HWND wnd)
{
    Host h;
    xcap::Set(Host::Callback, &h);
    {
        Library lib(wnd, false);
        lib.Batch(1, 2, 4);         // two of the four are late ...
        lib.Batch(2, 6, 4);         // ... and come first in the next Present
        lib.Batch(3, 4, 4);
        lib.Batch(4, 2, 4);         // late again, but in before the next Present
        lib.One();
        lib.One();
        lib.Batch(5, 4, 4);
        WaitCount(h, 20);
    }
    CHECK(h.seen.size() == 20);
    if (h.seen.size() == 20)
    {
        CHECK(Is(h, 0, 1, 1, 4) && h.seen[1].f.sourceFrame == 1);
        for (size_t i = 2; i < 8; ++i)
            CHECK(IsNobody(h, i));
        for (uint32_t j = 0; j < 4; ++j)
            CHECK(Is(h, 8 + j, 3, j + 1, 4));
        CHECK(h.seen[15].f.sourceFrame == 4 && h.seen[15].f.kind == F5LOW_CAPTURE_FRAME_SOURCE);
        for (uint32_t j = 0; j < 4; ++j)
            CHECK(Is(h, 16 + j, 5, j + 1, 4));
    }
    xcap::Set(nullptr, nullptr);
}

// Batches that really came out short (a start, a reset, DLSS-G without the focus): the sink does not stay out of step
static void Short(HWND wnd)
{
    Host h;
    xcap::Set(Host::Callback, &h);
    {
        Library lib(wnd, false);
        for (int i = 1; i <= 3; ++i)
            lib.Batch(i, 1, 4);     // "said 4, made 1", three times over
        lib.Batch(4, 4, 4);         // cannot be told from the late ones: unknown
        lib.Batch(5, 4, 4);
        lib.Batch(6, 4, 4);
        WaitCount(h, 15);
    }
    CHECK(h.seen.size() == 15);
    if (h.seen.size() == 15)
    {
        CHECK(h.seen[0].f.sourceFrame == 1);
        for (size_t i = 1; i < 7; ++i)
            CHECK(IsNobody(h, i));
        for (uint32_t j = 0; j < 4; ++j)
            CHECK(Is(h, 7 + j, 5, j + 1, 4) && Is(h, 11 + j, 6, j + 1, 4));
    }
    xcap::Set(nullptr, nullptr);
}

// Generation on / off or another count: what the library was told and what it does need not agree for one Present, so late frames of
// the Present before can be in it, in a number that looks like a batch of its own
static void CountChange(HWND wnd)
{
    Host h;
    xcap::Set(Host::Callback, &h);
    {
        Library lib(wnd, false);
        lib.fac->SetBurst(1);       // as intel.h / dlssg.h do on every change
        lib.Batch(1, 1, 1);
        lib.fac->SetBurst(4);
        lib.Batch(2, 7, 4);         // three late frames of the Present before, then its own four
        lib.Batch(3, 4, 4);
        lib.fac->SetBurst(1);
        lib.Batch(4, 4, 1);         // off, but the library still makes four: the first is not the source frame
        lib.Batch(5, 1, 1);
        WaitCount(h, 17);
    }
    CHECK(h.seen.size() == 17);
    if (h.seen.size() == 17)
    {
        CHECK(Is(h, 0, 1, 1, 1));
        for (size_t i = 1; i < 8; ++i)
            CHECK(IsNobody(h, i));
        for (uint32_t j = 0; j < 4; ++j)
            CHECK(Is(h, 8 + j, 3, j + 1, 4));
        for (size_t i = 12; i < 16; ++i)
            CHECK(IsNobody(h, i));
        CHECK(Is(h, 16, 5, 1, 1));
    }
    xcap::Set(nullptr, nullptr);
}

// Intel's real sequence (the count told after the Present), the library presenting from the host's thread and from its own
static void IntelSequence(HWND wnd)
{
    Host h;
    xcap::Set(Host::Callback, &h);
    const uint64_t mismatches = xcap::g_n.mismatches;
    {
        Library lib(wnd, false);
        for (uint32_t i = 0; i < 8; ++i)
            CHECK(SUCCEEDED(lib.Intel(i, 4, i >= 4)));
        WaitCount(h, 32);
    }
    CHECK(h.seen.size() == 32);
    for (size_t n = 0; n < h.seen.size(); ++n)
    {
        CHECK(Is(h, n, n / 4, static_cast<uint32_t>(n % 4) + 1, 4) && h.Painted(n) == static_cast<int>(n + 1));
        if (g_fail)
            break;
    }
    CHECK(xcap::g_n.mismatches == mismatches);
    xcap::Set(nullptr, nullptr);
}

// What f5lowCaptureSet accepts
static void SetInfo()
{
    const F5LowCaptureCallback fn = [](void*, const F5LowCaptureFrame*, F5LowCaptureRelease*) {};
    F5LowCaptureInfo info { F5LOW_CAPTURE_API_VERSION, sizeof(F5LowCaptureInfo), fn, nullptr };
    CHECK(xcap::SetInfo(&info) == F5LOW_CAPTURE_OK && xcap::Current());
    info.apiVersion = F5LOW_CAPTURE_API_VERSION + 1;
    CHECK(xcap::SetInfo(&info) == F5LOW_CAPTURE_ERROR_ARGUMENT && xcap::Current());
    info.apiVersion = F5LOW_CAPTURE_API_VERSION;
    info.structSize = sizeof(F5LowCaptureInfo) - 1;
    CHECK(xcap::SetInfo(&info) == F5LOW_CAPTURE_ERROR_ARGUMENT && xcap::Current());
    info.structSize = sizeof(F5LowCaptureInfo) + 8;     // a newer host's longer struct
    info.callback = nullptr;
    CHECK(xcap::SetInfo(&info) == F5LOW_CAPTURE_OK && !xcap::Current());
    CHECK(xcap::SetInfo(nullptr) == F5LOW_CAPTURE_OK);
}

// The presented frame's id is SetPresentId's: the constants of a later frame do not change it
static void PresentId()
{
    xcap::SourceId a;
    CHECK(a.Get() == F5LOW_CAPTURE_NO_FRAME);
    a.Tagged(5);                // a host that never calls SetPresentId
    CHECK(a.Get() == 5);
    a.Presented(7);
    CHECK(a.Get() == 7);
    a.Tagged(8);                // the next frame's constants, before frame 7's Present
    CHECK(a.Get() == 7);
}

// DLSS-G: the announced batch is what the library was last told, not what the next Apply will tell it
static void DlssgCount()
{
    xdlssg::Streamline s {};
    s.setOptions = [](const sl::ViewportHandle&, const sl::DLSSGOptions&) { return sl::Result::eOk; };
    const auto c = std::make_shared<xdlssg::Ctx>();
    c->sl = &s;
    c->enabled = c->inputsThisFrame = c->ngxChecked1 = true;
    c->maxGen = 5;
    c->numInterp = 3;
    c->Apply();
    c->numInterp = 1;           // not applied yet
    uint32_t frames = 0;
    uint64_t frame = 0;
    xdlssg::CaptureFeed(*c, frames, frame);
    CHECK(frames == 4);
}

// Destroy while the host holds the texture the library would draw into next: its Present fails and nothing is drawn over it
static void Closing(HWND wnd, bool stable)
{
    Host h;
    h.never = true;
    xcap::Set(Host::Callback, &h);
    const size_t ring = stable ? kBuffers : 12u;
    {
        Library lib(wnd, stable);
        std::thread other([&] {
            WaitCount(h, ring);
            Sleep(50);
            lib.fac->CaptureAbort();
        });
        HRESULT r = S_OK;
        size_t n = 0;
        for (; n < 40 && SUCCEEDED(r); ++n)
            r = lib.One();
        other.join();
        CHECK(FAILED(r) && n == ring);
        CHECK(FAILED(lib.One()));
        CHECK(h.seen.size() == ring);
        for (size_t i = 0; i < h.seen.size(); ++i)
            CHECK(h.Painted(i) == static_cast<int>(i + 1));
    }
    xcap::Set(nullptr, nullptr);
}

// A call of a callback that was cleared or replaced is waited for by every later Set, not only by the one that retired it: the host
// frees what the callback uses once a Set returns OK
static void Retired()
{
    struct Slow
    {
        std::atomic<bool> in { false }, out { false };
    };
    const F5LowCaptureCallback slow = [](void* user, const F5LowCaptureFrame*, F5LowCaptureRelease*) {
        Slow& s = *static_cast<Slow*>(user);
        s.in = true;
        Sleep(3000);
        s.out = true;
    };
    const F5LowCaptureCallback quick = [](void*, const F5LowCaptureFrame*, F5LowCaptureRelease*) {};
    for (const bool replaced : { false, true })
    {
        Slow s;
        CHECK(xcap::Set(slow, &s) == F5LOW_CAPTURE_OK);
        std::thread call([reg = xcap::Current()] {      // as a capture chain's thread calls it
            F5LowCaptureFrame f {};
            F5LowCaptureRelease r {};
            CHECK(xcap::Call(*reg, f, r));
        });
        while (!s.in)
            Sleep(1);
        CHECK(xcap::Set(replaced ? quick : nullptr, nullptr) == F5LOW_CAPTURE_STILL_RUNNING);
        const int32_t second = xcap::Set(nullptr, nullptr);
        CHECK(second != F5LOW_CAPTURE_OK || s.out);     // not OK while the first callback still runs
        call.join();
        CHECK(xcap::Set(nullptr, nullptr) == F5LOW_CAPTURE_OK);
    }
}

// The stats of a host built against a shorter struct: filled as far as it goes
static void Stats()
{
    F5LowCaptureStats s;
    memset(&s, 0xAB, sizeof(s));
    s.structSize = offsetof(F5LowCaptureStats, delivered);
    CHECK(xcap::GetStats(&s) == F5LOW_CAPTURE_OK && s.presented == xcap::g_n.presented && s.delivered == 0xABABABABABABABABull);
    s.structSize = 4;
    CHECK(xcap::GetStats(&s) == F5LOW_CAPTURE_ERROR_ARGUMENT && xcap::GetStats(nullptr) == F5LOW_CAPTURE_ERROR_ARGUMENT);
}

// A host that keeps maxHeld textures and releases the oldest only when the next frame is handed over
struct Keeper
{
    ID3D12Fence* fence = nullptr;       // frame s is released when it reaches s; signalled from the callback
    std::mutex m;
    std::vector<F5LowCaptureFrame> seen;
    static void __cdecl Callback(void* user, const F5LowCaptureFrame* f, F5LowCaptureRelease* r)
    {
        Keeper& k = *static_cast<Keeper*>(user);
        r->fence = k.fence;
        r->value = f->sequence;
        if (f->sequence > f->maxHeld)
            k.fence->Signal(f->sequence - f->maxHeld);
        std::lock_guard<std::mutex> l(k.m);
        k.seen.push_back(*f);
    }
};

static void KeepMaxHeld(HWND wnd, bool stable)
{
    Keeper k;
    CHECK(SUCCEEDED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&k.fence))));
    xcap::Set(Keeper::Callback, &k);
    constexpr uint32_t kFrames = 10, kBatch = 4;
    const uint32_t held = stable ? kBuffers - 2 : 12 - 1 - kBatch;
    const uint64_t unknown = xcap::g_n.unknown;
    {
        Library lib(wnd, stable);
        lib.fac->SetBurst(kBatch);
        for (uint32_t i = 0; i < kFrames; ++i)
        {
            const ULONGLONG t0 = GetTickCount64();
            CHECK(SUCCEEDED(stable ? lib.Batch(i, kBatch, kBatch) : lib.Intel(i, kBatch)));    // DLSS-G's sequence / Intel's
            CHECK(GetTickCount64() - t0 < 700);     // the 1 s wait for a frame's successor never runs out
            if (g_fail)
                break;
        }
        for (int i = 0; i < 2000; ++i, Sleep(1))
        {
            std::lock_guard<std::mutex> l(k.m);
            if (k.seen.size() >= kFrames * kBatch)
                break;
        }
        k.fence->Signal(1000000);
    }
    CHECK(k.seen.size() == kFrames * kBatch);
    for (size_t n = 0; n < k.seen.size(); ++n)
    {
        const F5LowCaptureFrame& f = k.seen[n];
        CHECK(f.maxHeld == held && f.sourceFrame == n / kBatch && f.index == n % kBatch + 1 && f.count == kBatch);
        if (g_fail)
            break;
    }
    CHECK(xcap::g_n.unknown == unknown);
    xcap::Set(nullptr, nullptr);
    k.fence->Release();
}

// A removed device ends the chain, counted. Last: it takes the WARP device with it.
static void Removed(HWND wnd)
{
    Host h;
    xcap::Set(Host::Callback, &h);
    const uint64_t removed = xcap::g_n.deviceRemoved;
    {
        Library lib(wnd, false);
        lib.One();
        WaitCount(h, 1);
        h.gpu.Idle();
        ID3D12Device5* d = nullptr;
        CHECK(SUCCEEDED(g_dev->QueryInterface(IID_PPV_ARGS(&d))));
        if (d)
        {
            d->RemoveDevice();
            d->Release();
            CHECK(lib.sc->Present(0, 0) == DXGI_ERROR_DEVICE_REMOVED);
            CHECK(xcap::g_n.deviceRemoved == removed + 1);
        }
    }
    xcap::Set(nullptr, nullptr);
}

// ---- no callback: the chain as ever --------------------------------------------------------------------------------
struct RealPresent
{
    UINT sync, flags;
    int painted;
};

// The real chain under the sink: what it is asked to present, in order, and what is in the buffer then
class SpyChain final : public scproxy::LogSwapChain
{
    std::vector<RealPresent>& log;
    std::mutex& m;
    Gpu gpu;
    ID3D12Resource* row = Readback(kPitch);

public:
    ID3D12CommandQueue* queue = nullptr;    // the chain's
    int other = 0;                          // Present1 calls
    SpyChain(IDXGISwapChain4* real, std::vector<RealPresent>& l, std::mutex& mx) : scproxy::LogSwapChain(real), log(l), m(mx) {}
    ~SpyChain() override { row->Release(); }
    HRESULT STDMETHODCALLTYPE Present(UINT si, UINT fl) override
    {
        ID3D12Resource* bb = nullptr;
        r->GetBuffer(r->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb));
        CopyRow(gpu.Begin(), bb, 0, row, 0, kPitch);
        gpu.cl->Close();
        ID3D12CommandList* l[] = { gpu.cl };
        queue->ExecuteCommandLists(1, l);       // behind the sink's copy into the buffer
        queue->Signal(gpu.fence, ++gpu.v);
        gpu.at[gpu.i] = gpu.v;
        gpu.Wait(gpu.v);
        uint8_t* p = nullptr;
        row->Map(0, nullptr, reinterpret_cast<void**>(&p));
        const int painted = p[0] | (p[1] << 8);
        row->Unmap(0, nullptr);
        bb->Release();
        {
            std::lock_guard<std::mutex> lk(m);
            log.push_back({ si, fl, painted });
        }
        return r->Present(si, fl);
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT si, UINT fl, const DXGI_PRESENT_PARAMETERS* p) override
    {
        ++other;
        return r->Present1(si, fl, p);
    }
};

class SpyFactory final : public scproxy::LogFactory
{
public:
    std::vector<RealPresent> log;
    std::mutex m;
    SpyChain* chain = nullptr;
    SpyFactory() : scproxy::LogFactory(g_fac) {}
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* d, HWND w, const DXGI_SWAP_CHAIN_DESC1* desc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs,
                                                     IDXGIOutput* o, IDXGISwapChain1** s) override
    {
        IDXGISwapChain1* one = nullptr;
        const HRESULT h = r->CreateSwapChainForHwnd(d, w, desc, fs, o, &one);
        IDXGISwapChain4* four = nullptr;
        if (FAILED(h) || FAILED(one->QueryInterface(IID_PPV_ARGS(&four))))
            return E_FAIL;
        one->Release();
        chain = new SpyChain(four, log, m);
        chain->queue = static_cast<ID3D12CommandQueue*>(d);
        *s = chain;
        return S_OK;
    }
};

// With no callback set: every Present of the library reaches the real chain, in order, with its picture, sync interval and flags
static void Off(HWND wnd)
{
    Host h;                         // never registered
    auto* spy = new SpyFactory;
    const uint64_t presented = xcap::g_n.presented;
    constexpr UINT kSync[] = { 0, 1, 0, 0, 2 };
    constexpr int kN = 25;
    {
        Gpu gpu;
        auto* fac = new xsink::SinkFactory(spy);
        DXGI_SWAP_CHAIN_DESC1 d {};
        d.Width = kW;
        d.Height = kH;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = kBuffers;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        IDXGISwapChain1* sc1 = nullptr;
        IDXGISwapChain3* sc = nullptr;
        CHECK(SUCCEEDED(fac->CreateSwapChainForHwnd(gpu.q, wnd, &d, nullptr, nullptr, &sc1)) && sc1);
        CHECK(SUCCEEDED(sc1->QueryInterface(IID_PPV_ARGS(&sc))));
        CHECK(!fac->CaptureFeed());
        ID3D12DescriptorHeap* rtv = RtvHeap();
        for (int i = 0; i < kN; ++i)
        {
            const UINT b = sc->GetCurrentBackBufferIndex();
            CHECK(b == static_cast<UINT>(i % kBuffers));
            ID3D12Resource* bb = nullptr;
            CHECK(SUCCEEDED(sc->GetBuffer(b, IID_PPV_ARGS(&bb))));
            const float c[4] = { (i + 1) / 255.0f, 0, 0, 1 };
            ID3D12GraphicsCommandList* cl = gpu.Begin();
            Transition(cl, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Clear(cl, rtv, bb, c, nullptr);
            Transition(cl, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
            gpu.Submit();
            bb->Release();
            CHECK(SUCCEEDED(sc->Present(kSync[i % 5], 0)));
        }
        for (int i = 0; i < 2000; ++i, Sleep(1))
        {
            std::lock_guard<std::mutex> l(spy->m);
            if (spy->log.size() >= kN)
                break;
        }
        Sleep(50);                  // nothing extra follows
        {
            std::lock_guard<std::mutex> l(spy->m);
            CHECK(spy->log.size() == kN && spy->chain && !spy->chain->other);
            for (size_t i = 0; i < spy->log.size(); ++i)
                CHECK(spy->log[i].sync == kSync[i % 5] && spy->log[i].flags == 0 && spy->log[i].painted == static_cast<int>(i + 1));
        }
        gpu.Idle();
        rtv->Release();
        sc->Release();
        sc1->Release();
        fac->Release();
    }
    CHECK(h.Count() == 0 && xcap::g_n.presented == presented);
    spy->Release();
}

// The host never releases: the library is held, then told no. Nothing is written over what the host holds.
static void Never(HWND wnd, bool stable)
{
    Host h;
    h.never = true;
    xcap::Set(Host::Callback, &h);
    const uint64_t timeouts = xcap::g_n.timeouts;
    xcap::g_waitMs = 100;
    xcap::g_giveUpMs = 400;
    {
        Library lib(wnd, stable);
        HRESULT r = S_OK;
        const ULONGLONG t0 = GetTickCount64();
        int n = 0;
        for (; n < 40 && SUCCEEDED(r); ++n)
            r = lib.One();
        CHECK(r == DXGI_ERROR_DEVICE_HUNG && GetTickCount64() - t0 >= 300 && GetTickCount64() - t0 < 3000);
        CHECK(n == static_cast<int>(stable ? kBuffers : 12u));
        CHECK(lib.One() == DXGI_ERROR_DEVICE_HUNG);
        WaitCount(h, stable ? kBuffers : 12);
        for (size_t i = 0; i < h.seen.size(); ++i)
            CHECK(h.Painted(i) == static_cast<int>(i + 1));
        CHECK(lib.sc->ResizeBuffers(0, kW, kH, DXGI_FORMAT_UNKNOWN, 0) == E_FAIL);      // still held: refused
    }                           // destroyed with textures held: bounded, the held ones are leaked
    CHECK(xcap::g_n.timeouts > timeouts);
    xcap::g_waitMs = 2000;
    xcap::g_giveUpMs = 10000;
    xcap::Set(nullptr, nullptr);
}

// Clearing the callback and destroying the context while the library stands in Present and a callback is running
static void InFlight(HWND wnd, bool abortIt)
{
    Host h;
    xcap::Set(Host::Callback, &h);
    const uint64_t lost = xcap::g_n.lost, presented = xcap::g_n.presented, delivered = xcap::g_n.delivered;
    std::atomic<int> calls { 0 };
    h.inside = [&] {
        ++calls;
        Sleep(20);
    };
    {
        Library lib(wnd, true);
        std::thread other([&] {
            WaitCount(h, 3);
            const ULONGLONG t0 = GetTickCount64();
            if (abortIt)
                lib.fac->CaptureAbort();
            else
                CHECK(xcap::Set(nullptr, nullptr) == F5LOW_CAPTURE_OK);
            CHECK(GetTickCount64() - t0 < 1000);
            const int at = calls;
            Sleep(100);
            CHECK(calls == at);     // no call after it returned
        });
        for (int i = 0; i < 20; ++i)
        {
            const HRESULT r = lib.Batch(i, 4, 4);
            CHECK(abortIt || SUCCEEDED(r));         // destroyed: the library is told
            if (FAILED(r))
                break;
        }
        other.join();
    }
    CHECK(h.seen.size() < 80);
    CHECK(abortIt || xcap::g_n.presented - presented == 80);
    CHECK((xcap::g_n.delivered - delivered) + (xcap::g_n.lost - lost) == xcap::g_n.presented - presented);   // every frame is one or the other
    xcap::Set(nullptr, nullptr);
}

static void Resize(HWND wnd, bool stable)
{
    Host h;
    xcap::Set(Host::Callback, &h);
    {
        Library lib(wnd, stable);
        for (int i = 0; i < 5; ++i)
            lib.Batch(i, 2, 2);
        lib.Drop();
        CHECK(SUCCEEDED(lib.sc->ResizeBuffers(0, kW, kH, DXGI_FORMAT_UNKNOWN, 0)));
        CHECK(h.Count() == 10);         // drained first
        lib.Take();
        for (int i = 5; i < 10; ++i)
            lib.Batch(i, 2, 2);
        WaitCount(h, 20);
    }
    CHECK(h.seen.size() == 20 && h.seen.back().f.sequence == 20);
    for (size_t i = 0; i < h.seen.size(); ++i)
        CHECK(h.Painted(i) == static_cast<int>(i + 1));
    xcap::Set(nullptr, nullptr);
}

static int Run()
{
    if (char v[8]; GetEnvironmentVariableA("CAPTURE_DEBUG", v, sizeof(v)))
    {
        ID3D12Debug* dbg = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg))))
            dbg->EnableDebugLayer(), dbg->Release();
    }
    IDXGIAdapter* warp = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&g_fac))) || FAILED(g_fac->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_dev))))
    {
        printf("capture_sink_test: no WARP device\n");
        return 1;
    }
    static int errors = 0;
    ID3D12InfoQueue1* iq = nullptr;     // CAPTURE_DEBUG: every error the debug layer finds fails the test
    if (SUCCEEDED(g_dev->QueryInterface(IID_PPV_ARGS(&iq))))
    {
        DWORD cookie = 0;
        iq->RegisterMessageCallback(
            [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY s, D3D12_MESSAGE_ID, LPCSTR text, void*) {
                if (s <= D3D12_MESSAGE_SEVERITY_ERROR && ++errors <= 8)
                    printf("debug layer: %s\n", text);
            },
            D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
        iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE);
        iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
    }
    const HWND wnd = HiddenWindow();
    CHECK(wnd);
    printf("no callback\n"), Off(wnd);
    for (const bool stable : { false, true })
    {
        printf("keeps maxHeld\n"), KeepMaxHeld(wnd, stable);
        printf("order\n"), Order(wnd, stable, false);
        printf("slow host\n"), Order(wnd, stable, true);
        printf("never released\n"), Never(wnd, stable);
        printf("resize\n"), Resize(wnd, stable);
        printf("closing\n"), Closing(wnd, stable);
    }
    printf("kinds\n"), Kinds(wnd);
    printf("late\n"), Late(wnd);
    printf("count change\n"), CountChange(wnd);
    printf("intel sequence\n"), IntelSequence(wnd);
    printf("set\n"), SetInfo();
    printf("short\n"), Short(wnd);
    printf("present id\n"), PresentId();
    printf("dlssg count\n"), DlssgCount();
    printf("retired callback\n"), Retired();
    printf("stats\n"), Stats();
    printf("cleared in flight\n"), InFlight(wnd, false);
    printf("aborted in flight\n"), InFlight(wnd, true);
    if (iq)
    {
        printf("debug layer: %d errors\n", errors);
        CHECK(!errors);
        iq->Release();
    }
    printf("device removed\n"), Removed(wnd);
    return 0;
}
} // namespace host

// ---- the GPU part ----------------------------------------------------------------------------------------------------------------
namespace gpu
{
constexpr UINT kW = 1920, kH = 1080, kRw = 1280, kRh = 720, kPitch = kW * 4;
constexpr int kStep = 12, kBar = 120, kSpan = 1800;    // the bar goes to and fro, turning on a frame (every 150th)

static int BarAt(int frame)
{
    const int p = (frame * kStep) % (2 * kSpan);
    return p <= kSpan ? p : 2 * kSpan - p;
}

struct Got
{
    F5LowCaptureFrame f;
};

struct Host
{
    Gpu gpu;
    UINT64 cap = 0;
    ID3D12Resource* rows = nullptr;
    std::mutex m;
    std::vector<Got> got;
    static void __cdecl Callback(void* user, const F5LowCaptureFrame* f, F5LowCaptureRelease* r)
    {
        Host& h = *static_cast<Host*>(user);
        std::lock_guard<std::mutex> l(h.m);
        if (h.got.size() >= h.cap)
            return;
        h.gpu.q->Wait(f->readyFence, f->readyValue);
        CopyRow(h.gpu.Begin(), f->texture, kH / 2, h.rows, h.got.size() * kPitch, kPitch);
        r->fence = h.gpu.fence;
        r->value = h.gpu.Submit();
        h.got.push_back({ *f });
    }
};

static ID3D12Resource* Texture(UINT w, UINT h, DXGI_FORMAT f)
{
    D3D12_HEAP_PROPERTIES hp { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC rd {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.Format = f;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource* r = nullptr;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&r));
    return r;
}

static void DllLog(const char* message, xefg_swapchain_logging_level_t level, void*)
{
    printf("  [dll %d] %s\n", static_cast<int>(level), message);
}

#define LOADFN(name) \
    auto name = reinterpret_cast<decltype(&::name)>(GetProcAddress(dll, #name)); \
    if (!name)                                                                    \
    {                                                                             \
        printf("missing export %s\n", #name);                                     \
        return 1;                                                                 \
    }

static int Run(int argc, char** argv)
{
    if (argc < 6)
    {
        printf("usage: capture_sink_test --gpu <f5low.dll> <libxell.dll> <generated> <correct|zero> [frames]\n");
        return 1;
    }
    const uint32_t wanted = static_cast<uint32_t>(atoi(argv[4]));
    const bool right = strcmp(argv[5], "correct") == 0;
    const int frames = argc > 6 ? atoi(argv[6]) : 1000;
    CreateDXGIFactory1(IID_PPV_ARGS(&g_fac));
    for (UINT i = 0; !g_dev; ++i)
    {
        IDXGIAdapter1* a = nullptr;
        if (g_fac->EnumAdapters1(i, &a) != S_OK)
            break;
        DXGI_ADAPTER_DESC1 d;
        a->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            D3D12CreateDevice(a, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev));
        a->Release();
    }
    HMODULE dll = LoadLibraryA(argv[2]);
    HMODULE xm = LoadLibraryA(argv[3]);
    if (!g_dev || !dll || !xm)
    {
        printf("no device / cannot load the DLLs\n");
        return 1;
    }
    LOADFN(xefgSwapChainD3D12CreateContext);
    LOADFN(xefgSwapChainD3D12BuildPipelines);
    LOADFN(xefgSwapChainD3D12InitFromSwapChainDesc);
    LOADFN(xefgSwapChainD3D12GetSwapChainPtr);
    LOADFN(xefgSwapChainD3D12TagFrameResource);
    LOADFN(xefgSwapChainTagFrameConstants);
    LOADFN(xefgSwapChainSetEnabled);
    LOADFN(xefgSwapChainSetNumInterpolatedFrames);
    LOADFN(xefgSwapChainGetProperties);
    LOADFN(xefgSwapChainSetLoggingCallback);
    LOADFN(xefgSwapChainSetLatencyReduction);
    LOADFN(xefgSwapChainSetPresentId);
    LOADFN(xefgSwapChainDestroy);
    LOADFN(f5lowCaptureSet);
    LOADFN(f5lowCaptureGetStats);

    Gpu game;
    Host h;
    h.cap = static_cast<UINT64>(frames) * 6 + 16;
    h.rows = Readback(h.cap * kPitch);
    const F5LowCaptureInfo ci { F5LOW_CAPTURE_API_VERSION, sizeof(F5LowCaptureInfo), Host::Callback, &h };
    CHECK(f5lowCaptureSet(&ci) == F5LOW_CAPTURE_OK);

    xefg_swapchain_handle_t x = nullptr;
    if (xefgSwapChainD3D12CreateContext(g_dev, &x) != 0 || !x)
    {
        printf("CreateContext failed\n");
        return 1;
    }
    xefgSwapChainSetLoggingCallback(x, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, DllLog, nullptr);
    void* xell = nullptr;
    auto xellCreate = reinterpret_cast<int(__cdecl*)(ID3D12Device*, void**)>(GetProcAddress(xm, "xellD3D12CreateContext"));
    auto xellMode = reinterpret_cast<int(__cdecl*)(void*, const uint32_t*)>(GetProcAddress(xm, "xellSetSleepMode"));
    auto xellMarker = reinterpret_cast<int(__cdecl*)(void*, uint32_t, int)>(GetProcAddress(xm, "xellAddMarkerData"));
    if (xellCreate && xellMode && xellCreate(g_dev, &xell) == 0)
    {
        const uint32_t p[2] = { 0, 1 };     // no cap, low latency on (XeFG wants it)
        xellMode(xell, p);
        xefgSwapChainSetLatencyReduction(x, xell);
    }
    xefgSwapChainD3D12BuildPipelines(x, nullptr, 1, XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH);

    // The window the chain is made for is hidden. DLSS-G generated only for the foreground window in this test: CAPTURE_FRONT puts
    // one in front - the chain's own, or (CAPTURE_FRONT=child / hiddenchild) the chain's on a child of it, as a player would have it.
    HWND wnd = HiddenWindow(), top = nullptr;
    char on[16] {};
    if (GetEnvironmentVariableA("CAPTURE_FRONT", on, sizeof(on)))
    {
        top = wnd;
        if (strstr(on, "child"))
            wnd = CreateWindowA("capture_sink_test", "", WS_CHILD | (strcmp(on, "child") ? 0 : WS_VISIBLE), 0, 0, 64, 64, top, nullptr,
                                GetModuleHandleA(nullptr), nullptr);
        ShowWindow(top, SW_SHOW);
    }
    unsigned taken = 0, lacking = 0, behind = 0;    // behind: source frames presented while another window was in front
    auto takeFront = [&] {
        if (!top || GetForegroundWindow() == top)
            return;
        INPUT alt[2] {};     // a synthetic Alt lets a background process take the focus (as repro_test)
        alt[0].type = alt[1].type = INPUT_KEYBOARD;
        alt[0].ki.wVk = alt[1].ki.wVk = VK_MENU;
        alt[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, alt, sizeof(INPUT));
        SetForegroundWindow(top) ? ++taken : ++lacking;
    };
    takeFront();
    DXGI_SWAP_CHAIN_DESC1 sd {};
    sd.Width = kW;
    sd.Height = kH;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 3;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    xefg_swapchain_d3d12_init_params_t ip {};
    ip.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
    ip.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
    IDXGISwapChain4* sc = nullptr;
    if (xefgSwapChainD3D12InitFromSwapChainDesc(x, wnd, &sd, nullptr, game.q, g_fac, &ip) != 0 ||
        xefgSwapChainD3D12GetSwapChainPtr(x, IID_PPV_ARGS(&sc)) != 0 || !sc)
    {
        printf("swap chain failed\n");
        return 1;
    }
    xefg_swapchain_properties_t props {};
    xefgSwapChainGetProperties(x, &props);
    const uint32_t generated = (std::min)(wanted, (std::max)(1u, props.maxSupportedInterpolations));
    xefgSwapChainSetNumInterpolatedFrames(x, generated);
    printf("generated per frame: %u asked, %u (library maximum %u)\n", wanted, generated, props.maxSupportedInterpolations);

    ID3D12DescriptorHeap* rtv = RtvHeap();
    ID3D12Resource* mv = Texture(kRw, kRh, DXGI_FORMAT_R16G16_FLOAT);
    ID3D12Resource* depth = Texture(kRw, kRh, DXGI_FORMAT_R32_FLOAT);
    const HANDLE wait = sc->GetFrameLatencyWaitableObject();
    xefg_swapchain_frame_constant_data_t fc {};
    fc.motionVectorScaleX = fc.motionVectorScaleY = 1.0f;
    fc.frameRenderTime = 16.0f;
    for (int i = 0; i < 4; ++i)     // a camera that does not move
        fc.viewMatrix[i * 5] = 1.0f;
    fc.projectionMatrix[0] = 1.0f;
    fc.projectionMatrix[5] = 1.778f;
    fc.projectionMatrix[11] = 1.0f;
    fc.projectionMatrix[14] = 0.1f;     // inverted depth, far at infinity

    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
    bool failed = false;
    char fps[8] {};
    GetEnvironmentVariableA("CAPTURE_FPS", fps, sizeof(fps));
    const ULONGLONG periodMs = atoi(fps) > 0 ? 1000 / atoi(fps) : 0;
    ULONGLONG next = GetTickCount64();
    xefgSwapChainSetEnabled(x, 1);
    for (int frame = 0; frame < frames && !failed; ++frame)
    {
        for (MSG msg; PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE);)
            DispatchMessageA(&msg);
        if (frame % 30 == 0)
            takeFront();
        behind += top && GetForegroundWindow() != top;
        WaitForSingleObject(wait, 1000);
        if (periodMs)       // a source frame rate (CAPTURE_FPS; none: as fast as the sink takes them)
        {
            for (const ULONGLONG t = next; GetTickCount64() < t;)
                Sleep(1);
            next = (std::max)(next + periodMs, GetTickCount64());
        }
        const uint32_t id = static_cast<uint32_t>(frame);
        if (xell)
            for (int m = 0; m < 3; ++m)
                xellMarker(xell, id, m);
        ID3D12Resource* bb = nullptr;
        sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb));
        ID3D12GraphicsCommandList* cl = game.Begin();
        const int bx = BarAt(frame), dx = frame ? bx - BarAt(frame - 1) : 0;
        const float ground[4] = { 26 / 255.f, 30 / 255.f, 38 / 255.f, 1 }, barColour[4] = { 230 / 255.f, 204 / 255.f, 51 / 255.f, 1 };
        const float still[4] = { 0, 0, 0, 0 }, moved[4] = { -dx * static_cast<float>(kRw) / kW, 0, 0, 0 }, flat[4] = { 0.5f, 0, 0, 0 };
        const D3D12_RECT bar { bx, 0, bx + kBar, static_cast<LONG>(kH) };
        const D3D12_RECT barR { bx * static_cast<LONG>(kRw) / static_cast<LONG>(kW), 0, (bx + kBar) * static_cast<LONG>(kRw) / static_cast<LONG>(kW), static_cast<LONG>(kRh) };
        Transition(cl, bb, D3D12_RESOURCE_STATE_PRESENT, rt);
        Clear(cl, rtv, bb, ground, nullptr);
        Clear(cl, rtv, bb, barColour, &bar);
        Transition(cl, bb, rt, D3D12_RESOURCE_STATE_PRESENT);
        Transition(cl, mv, read, rt);
        Clear(cl, rtv, mv, still, nullptr);
        if (right)
            Clear(cl, rtv, mv, moved, &barR);
        Transition(cl, mv, rt, read);
        Transition(cl, depth, read, rt);
        Clear(cl, rtv, depth, flat, nullptr);
        Transition(cl, depth, rt, read);
        xefg_swapchain_d3d12_resource_data_t rd {};
        rd.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        rd.incomingState = read;
        rd.resourceSize = { kRw, kRh };
        rd.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
        rd.pResource = mv;
        xefgSwapChainD3D12TagFrameResource(x, cl, id, &rd);
        rd.type = XEFG_SWAPCHAIN_RES_DEPTH;
        rd.pResource = depth;
        xefgSwapChainD3D12TagFrameResource(x, cl, id, &rd);
        fc.resetHistory = frame == 0;
        xefgSwapChainSetPresentId(x, id);
        xefgSwapChainTagFrameConstants(x, id, &fc);
        if (xell)
            xellMarker(xell, id, 3);
        game.Submit();
        bb->Release();
        if (xell)
            xellMarker(xell, id, 4);
        const HRESULT hr = sc->Present(0, DXGI_PRESENT_ALLOW_TEARING);
        if (FAILED(hr) || FAILED(g_dev->GetDeviceRemovedReason()))
        {
            printf("frame %d: Present 0x%08lx, device 0x%08lx\n", frame, static_cast<unsigned long>(hr), static_cast<unsigned long>(g_dev->GetDeviceRemovedReason()));
            failed = true;
        }
    }
    Sleep(500);     // the last batch
    game.Idle();
    F5LowCaptureStats st { sizeof(F5LowCaptureStats) };
    f5lowCaptureGetStats(&st);
    xefgSwapChainSetEnabled(x, 0);
    sc->Release();
    xefgSwapChainDestroy(x);
    f5lowCaptureSet(nullptr);
    h.gpu.Idle();

    // ---- what came out ----
    size_t outOfOrder = 0, repeated = 0, unknown = 0, gen = 0, source = 0, off = 0, offTurn = 0, noBar = 0, unknownLate = 0, outside = 0, standing = 0;
    double worstGen = 0, worstSrc = 0, prevExp = -1e9;
    const uint8_t* prevRow = nullptr;
    double prevAt = 0;
    uint32_t presents = 0, maxCount = 0, shortBatches = 0;
    std::set<std::pair<uint64_t, uint32_t>> places;
    uint8_t* p = nullptr;
    h.rows->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (size_t n = 0; n < h.got.size(); ++n)
    {
        const F5LowCaptureFrame& f = h.got[n].f;
        const F5LowCaptureFrame* prev = n ? &h.got[n - 1].f : nullptr;
        if (prev && (f.sequence != prev->sequence + 1 || (f.sourcePresent && f.sourcePresent < prev->sourcePresent) ||
                     (f.index && prev->index && f.sourcePresent == prev->sourcePresent && f.index != prev->index + 1)))
            ++outOfOrder;
        if (f.kind == F5LOW_CAPTURE_FRAME_UNKNOWN)
        {
            ++unknown;
            unknownLate += f.sequence > 3ull * (generated + 1);     // the first batches after the history reset may come out short
            continue;
        }
        f.kind == F5LOW_CAPTURE_FRAME_GENERATED ? ++gen : ++source;
        presents = (std::max)(presents, static_cast<uint32_t>(f.sourcePresent));
        maxCount = (std::max)(maxCount, f.count);
        if (f.kind == F5LOW_CAPTURE_FRAME_SOURCE && f.count < generated + 1)
            ++shortBatches;
        if (!places.insert({ f.sourcePresent, f.index }).second)
            ++repeated;
        // where the bar must be: the source frame's place, or index/count of the way there from the one before
        const int k = static_cast<int>(f.sourceFrame);
        const double to = BarAt(k), from = k ? BarAt(k - 1) : to;
        const double expected = from + (to - from) * f.index / f.count;
        const uint8_t* row = p + n * kPitch;
        double mass = 0, moment = 0;    // how much of each pixel is bar, from its red
        for (UINT i = 0; i < kW; ++i)
        {
            const double w = (std::min)(1.0, (std::max)(0.0, (row[4 * i] - 26) / (230.0 - 26)));
            mass += w;
            moment += w * (i + 0.5);
        }
        if (mass < kBar / 2)
        {
            ++noBar;
            continue;
        }
        const double at = moment / mass - kBar / 2, lo = (std::min)(from, to), hi = (std::max)(from, to);
        const bool turning = k % (kSpan / kStep) <= 1;
        // belongs to this source frame: between it and the one before; and further along than the frame before it
        outside += !turning && (at < lo - 0.75 || at > hi + 0.75);
        standing += !turning && prevRow && (at - prevAt) * (to - from) <= 0;
        prevAt = at;
        const double err = std::fabs(at - expected);
        const bool source_ = f.kind == F5LOW_CAPTURE_FRAME_SOURCE;
        double& worst = source_ ? worstSrc : worstGen;
        worst = (std::max)(worst, err);
        if (err > 1.0)
        {
            turning ? ++offTurn : ++off;
            if (!turning && off <= 5)
                printf("  off: frame %d (source %llu) %u/%u centre %.1f expected %.1f width %.0f\n", static_cast<int>(n),
                       static_cast<unsigned long long>(f.sourceFrame), f.index, f.count, at, expected, mass);
        }
        if (prevRow && std::memcmp(row, prevRow, kPitch) == 0 && std::fabs(expected - prevExp) >= 1.5)
            ++repeated;
        prevRow = row;
        prevExp = expected;
    }
    if (top)
        printf("foreground: taken %u times, refused %u times, %u frames without it\n", taken, lacking, behind);
    printf("RESULT gen=%u motion=%s source_in=%d out=%zu generated=%zu source=%zu unknown=%zu lost=%llu timeouts=%llu mismatches=%llu "
           "out_of_order=%zu repeated=%zu short_batches=%u last_present=%u no_bar=%zu outside_its_interval=%zu not_advancing=%zu off_by_more_than_1px=%zu (at_turns=%zu) worst_err_generated=%.1f worst_err_source=%.1f\n",
           generated, right ? "correct" : "zero", frames, h.got.size(), gen, source, unknown, static_cast<unsigned long long>(st.lost),
           static_cast<unsigned long long>(st.timeouts), static_cast<unsigned long long>(st.mismatches), outOfOrder, repeated, shortBatches, presents, noBar,
           outside, standing, off, offTurn, worstGen, worstSrc);
    CHECK(!failed && st.lost == 0 && st.timeouts == 0 && outOfOrder == 0 && repeated == 0 && unknownLate == 0 && noBar == 0);
    CHECK(source + unknown >= static_cast<size_t>(frames) && source + 2 >= static_cast<size_t>(frames) && !outside && !standing && maxCount == generated + 1 && worstSrc <= 1.0 && !off);
    return 0;
}
} // namespace gpu

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool real = argc > 1 && strcmp(argv[1], "--gpu") == 0;
    if (real ? gpu::Run(argc, argv) : host::Run())
        return 1;
    if (g_fail)
    {
        printf("capture_sink_test: %d FAILED\n", g_fail);
        return 1;
    }
    printf("capture_sink_test: PASS\n");
    return 0;
}
