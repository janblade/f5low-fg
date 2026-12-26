// f5low_capture.h - "capture mode" of f5low.dll's present sink: the frames Intel XeFG (Generator=intel) and DLSS-G (Generator=dlssg)
// present are handed to the host as textures instead of being shown. docs/GENERATORS.md "Capture mode".
//
// Set the callback BEFORE xefgSwapChainD3D12InitFromSwapChainDesc: a Generator=intel or dlssg swap chain made while a callback is set
// is a capture chain for its whole life. It never presents on the real swap chain, does no pacing and never sleeps between frames.
// While a callback is set, every init that would give another chain fails with XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED (and a log
// line): another generator (XeFG Tensor, forwarding to Intel's library), InitFromSwapChain, a chain that did not come out on
// f5low's present sink. The frames API (f5low_frames.h) is not touched by this. With no callback set nothing changes.
//
// The callback runs on a thread of the chain's own, once per frame the library presents, in order, with no f5low lock held. It must
// return promptly and must not call Destroy, ResizeBuffers or Release on the chain. The library blocks while the host is behind: no
// frame is dropped silently. The host releases a texture through F5LowCaptureRelease; its fence must reach its value without the
// host's own Present / Destroy / ResizeBuffers call having to return first, or the wait runs into its bound (counted; the chain then
// refuses to present; 10 s).
//
// A callback that never returns: the library's Present fails after those 10 s, and clearing the callback returns STILL_RUNNING after
// 2 s. Destroying the context (the release of the chain) waits for the chain's thread and does NOT return.
//
// Texture reuse: the library's Present returns success only when the texture the library draws into next is released. When the chain
// gives up, sees the device removed or is being destroyed, that Present returns an error instead. f5low cannot stop a library that
// draws anyway (DLSS-G keeps its buffer pointers): after such an error, or during Destroy, do not rely on the content of a texture
// still held. Textures the host has not released when the chain is torn down (after 500 ms) are leaked on purpose, so that nothing
// is freed under it; a leaked texture keeps the D3D12 device alive.
//
// Which source frame a frame belongs to is not guessed: where f5low can see that it cannot know, the frame is UNKNOWN. When the
// library presents another number of frames for a Present than it said (DLSS-G does after a start or a reset, and every time without
// the focus; a late library looks the same), the frames of the host's next Present are UNKNOWN with no source; that Present waits for
// the late ones (until nothing has come for 50 ms). The same for the first Present after generation went on or off or the frame count
// changed. Two cases are not caught: a library that stands still for more than 50 ms in two Presents in a row, and one that presents
// more frames than it said, with no such change, and the extra ones only after that Present of the host's returned.
//
// DLSS-G: in the no-game tests it generated only while the chain's top-level window was the foreground window (a visible child of
// it did as well; a hidden window did not). Without that, each of the host's Presents hands over one frame of kind UNKNOWN (the first
// one still names its source frame) and takes about 50 ms longer. maxHeld is small there (the chain's buffer count - 2): copy
// a frame out rather than keep it.
#pragma once

#include <stdint.h>

#include <d3d12.h>
#include <dxgiformat.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define F5LOW_CAPTURE_API_VERSION 1u

// Results (int32_t)
#define F5LOW_CAPTURE_OK 0
#define F5LOW_CAPTURE_STILL_RUNNING 1   // set / cleared, but a call of an earlier callback has not returned (waited 2 s)
#define F5LOW_CAPTURE_ERROR_ARGUMENT (-1)

#ifdef F5LOW_FRAMES_EXPORTS
#define F5LOW_CAPTURE_API __declspec(dllexport)
#else
#define F5LOW_CAPTURE_API __declspec(dllimport)
#endif

// F5LowCaptureFrame::kind
#define F5LOW_CAPTURE_FRAME_UNKNOWN 0u   // f5low cannot tell (see "which source frame" above)
#define F5LOW_CAPTURE_FRAME_GENERATED 1u // a generated frame, between the source frame before and sourceFrame
#define F5LOW_CAPTURE_FRAME_SOURCE 2u    // the host's own frame

#define F5LOW_CAPTURE_NO_FRAME UINT64_MAX

typedef struct F5LowCaptureFrame
{
    uint32_t structSize;          // sizeof of this struct as f5low knows it
    uint32_t kind;                // F5LOW_CAPTURE_FRAME_*
    ID3D12Resource* texture;      // valid until the release fence below is reached (AddRef it to keep the object past the chain)
    D3D12_RESOURCE_STATES state;  // the state it is in, and must be in again when released (COMMON)
    uint32_t width;
    uint32_t height;
    DXGI_FORMAT format;
    ID3D12Fence* readyFence;      // the content is complete once readyFence reaches readyValue. The chain's own, freed with it: AddRef to
                                  // keep it longer
    uint64_t readyValue;
    uint64_t sequence;            // 1, 2, ... for every frame the library presented on this chain; a gap is a lost frame
    uint64_t sourceFrame;         // XeFG frame id (SetPresentId; a host that never calls it: the constants') of its source frame;
                                  // F5LOW_CAPTURE_NO_FRAME unknown
    uint64_t sourcePresent;       // the host's Present call it belongs to (1, 2, ...); 0 unknown
    uint32_t index;               // position in its batch, 1..count; 0 unknown
    uint32_t count;               // batch size: the generated frames and the source frame; 0 unknown
    // Keep at most this many textures past their callback; releasing the oldest on the next callback is then enough. More, and
    // the library stands still (a frame comes out UNKNOWN after 1 s, or the chain gives up). DLSS-G: the chain's BufferCount - 2
    // (a generated frame is handed over once the next one arrived; make the chain with 3 buffers or more - with 2 nothing can be
    // kept). Intel: a batch's frames are handed over once all of them arrived, so 12 textures - the largest batch so far - 1.
    // Never said as less than 1. It only goes down: when the frame count is raised on a running Intel chain it goes down with that
    // batch, whose frames the host cannot see first - keep no more than 1 across SetNumInterpolatedFrames / SetEnabled.
    uint32_t maxHeld;
} F5LowCaptureFrame;

// Zeroed by f5low before the call. fence null: the host is done with the texture when the callback returns. Else f5low takes a
// reference on the fence and does not let the library write the texture again before the fence reaches value.
// It has no structSize and is written by the host: it can only grow with a new apiVersion.
typedef struct F5LowCaptureRelease
{
    ID3D12Fence* fence;
    uint64_t value;
} F5LowCaptureRelease;

typedef void(__cdecl* F5LowCaptureCallback)(void* user, const F5LowCaptureFrame* frame, F5LowCaptureRelease* release);

typedef struct F5LowCaptureInfo
{
    uint32_t apiVersion;           // F5LOW_CAPTURE_API_VERSION
    uint32_t structSize;           // sizeof(F5LowCaptureInfo)
    F5LowCaptureCallback callback; // null: clear
    void* user;
} F5LowCaptureInfo;

// Totals for the process, over all capture chains
typedef struct F5LowCaptureStats
{
    uint32_t structSize;           // set by the host: sizeof(F5LowCaptureStats); that much is filled, at most
    uint32_t reserved;
    uint64_t presented;            // frames the library presented
    uint64_t delivered;            // frames handed to the callback
    uint64_t lost;                 // presented - delivered so far, except those still queued (callback cleared, chain destroyed, timeout)
    uint64_t timeouts;             // waits for the host that took 2 s (and each further 2 s), teardowns that found a texture held
    uint64_t deviceRemoved;        // chains that saw the device removed
    uint64_t unknown;              // frames delivered with kind unknown
    uint64_t mismatches;           // batches that had another number of frames than the library said
} F5LowCaptureStats;

// Sets or (info null, or info->callback null) clears the callback, for chains made afterwards. Clearing or replacing also ends the
// calls on the chains made before (their frames count as lost) and waits up to 2 s for the calls in progress, those of every
// earlier callback included, unless made from inside the callback: OK then says that none of them runs any more. STILL_RUNNING:
// keep what they use and call again (the new registration is in place either way).
F5LOW_CAPTURE_API int32_t f5lowCaptureSet(const F5LowCaptureInfo* info);
F5LOW_CAPTURE_API int32_t f5lowCaptureGetStats(F5LowCaptureStats* stats);

#ifdef __cplusplus
}
#endif
