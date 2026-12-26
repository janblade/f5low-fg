# Generators

f5low.dll is a frame generation **host**. OptiScaler drives it through Intel's XeSS-FG swap chain API (the
`xefgSwapChain*` exports, headers from Intel's public SDK). Behind that API the host owns the parts every generator
shares: the swap chain the game sees, frame input staging, pacing, presentation, latency reporting (XeLL calls),
the UI/letterbox rules. A **generator** only makes the in-between frames.

Three generators run: **own** (XeFG Tensor), **dlssg** (NVIDIA DLSS-G through a private copy of the player's Streamline,
RTX 20 and newer, 2x to 6x on every tier: native on RTX 50, unlocked in memory on RTX 20/30/40, see "dlssg" below) and **intel**
(Intel's libxess_fg, the one the own generator reads, unlocked in memory to 6x, see "intel" below). `fsr` is registered and selectable, reports
"not available yet" in the log, and runs `own`; its design is below (see "What is ready").

## Choosing a generator

`F5LOW_GENERATOR` (env, set by OptiScaler before each `xefgSwapChainD3D12CreateContext`), else the old name
`XEFG_CUDA_GENERATOR` (env), else `Generator=` in f5low.ini (`GeneratorSetting()` in `src/xefg_cuda.cpp`, next to the
other settings). Values, case insensitive: `own` (default), `intel`, `dlssg`, `fsr`; anything else logs
`f5low: generator "<value>" is unknown (own, intel, dlssg, fsr) - running own` and runs `own`.

A generator that is not available logs one line and the host runs `own`: `f5low: generator <name> not available yet, running own`
for `fsr` (`src/generators/stubs.h`, `GenCaps::available = false`). **`dlssg` and `intel` never fall back**: when the player picks `dlssg` and it
cannot start (no NVIDIA GPU, below RTX 20, no usable Streamline, a DLSS-G build the unlock does not recognise, slInit failing),
`f5low: generator dlssg not available (<reason>) - frame generation is off (no fallback to own)` is logged, `f5lowGetStatus` says 3 with
`dlssg unavailable: <reason>`, `xefgSwapChainD3D12CreateContext` returns `XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DEVICE` and no own context is
made. Switching to XeFG Tensor is the player's choice, never automatic. The generator that runs is logged once at context creation:
`f5low: generator own (XeFG Tensor)` or `f5low: generator dlssg (DLSS-G)`.

## What each vendor library owns

| | own | intel (libxess_fg) | dlssg (Streamline DLSS-G) | fsr (FidelityFX FG) |
|---|---|---|---|---|
| Makes frames from | our recipe/pack | its own network | NVIDIA driver/model | its own optical flow + interpolation |
| Gets inputs by | host hands colour/motion/depth | `xefgSwapChainTagFrameResource` | `slSetTagForFrame` | prepare + dispatch descs |
| Can return frames without presenting | yes | no: presents on its swap chain | no: presents on its swap chain proxy | **yes**: `ffxDispatchDescFrameGeneration` writes `outputs[]` on a command list we give it |
| Paces itself | no (host; with `DriverPacing` on, the default on NVIDIA behind OptiScaler 0.1.37 or newer, the NVIDIA driver spaces the flips) | yes, on the chain's latency waitable | yes (driver flip metering, Reflex) | yes when its swap chain is used; no when we dispatch |
| Max generated frames | pack/recipe (5) | `xefgSwapChainGetProperties` (3 native on 1.3.4.95) | `DLSSGState::numFramesToGenerateMax` (1-5 by GPU) | `numGeneratedFrames` into `outputs[4]` (version dependent) |
| Latency partner | XeLL calls by host (`DriverPacing=1`: Reflex Sync with the frame generation multiplier as well) | XeLL (its own) | Reflex (required) | Anti-Lag 2 optional |
| Frame id rule | host | host passes ids | `FrameToken` | `frameID` must step by exactly 1 or it resets |
| GPU | NVIDIA (CUDA / NVAPI cubins) | any D3D12 GPU | NVIDIA RTX 40+ (multi-frame 50+) | any |

## Two backend shapes

Every library falls in one of two shapes. The code carries the present sink (dlssg); the frames-only shape exists for the own generator only, as the swapchain-less "Frames only API" below.

**Frames only** (`own`, `fsr` through its dispatch): the host calls the generator once per app frame with the
inputs and the interpolation points `t = k / (n + 1)`, and gets n frames back on the GPU. The host paces and
presents them exactly as today.

**Present sink** (`dlssg` today; `intel`, and `fsr` if its swap chain turns out to be needed): the library insists on
presenting. The host gives it a **sink** (`src/sink/sink.h`, `scproxy.h`), a proxy swap chain and factory of ours, and every
`Present` the library makes is queued and shown on the real swap chain by the sink's own thread. The sink has two modes:
spaced (Intel: the library's own pacing is neutralised by handing it an always-signalled latency waitable, so its burst arrives
back to back and the sink spaces it) and stable buffers (DLSS-G: it takes its buffers once and draws into
`buffer[GetCurrentBackBufferIndex()]`; `GetBuffer(i)` is staging texture i and Present returns when the next index's texture is
out of the queue and copied). Proven with Intel 1.3.4.95 in the harness (libxess-weights, 2026-10-29/31): real-chain
present gaps at 6x / 30 fps sd 0.29 ms, p99 6.15 ms (Intel presenting itself: sd 2.10, p99 11.86); resize,
exclusive full screen in and out, and a menu stretch (bursts split by arrival gap) all pass. The dlssg numbers are under "dlssg" below.

```cpp
struct GenInputs {            // one app frame, already staged by the host (valid until Release)
    ID3D12Resource* colour;   // HUD-less colour when UI composition picks it, else the back buffer
    ID3D12Resource* motion;
    ID3D12Resource* depth;
    ID3D12Resource* ui;       // may be null
    D3D12_RECT      area;     // interpolation area (letterbox)
    uint64_t        frameId;  // steps by exactly one; a jump = reset
    bool            reset;    // camera cut
    const float*    constants;// motion scale, jitter, camera matrices as the API tagged them
};

struct GenCaps {
    uint32_t maxGenerated;    // highest n this backend can do on this GPU
    bool     presentsItself;  // true = present-sink shape
    bool     anyGpu;          // false = NVIDIA only (greys F5Low's entry in OptiScaler)
    const char* name;         // log and overlay
};

class IGenerator {
public:
    virtual ~IGenerator() = default;
    // Frames-only and sink both: create on the game's device and queue, for this output size and format.
    virtual bool     Init(ID3D12Device* dev, ID3D12CommandQueue* queue, uint32_t w, uint32_t h, DXGI_FORMAT fmt,
                          uint32_t maxGenerated) = 0;
    virtual GenCaps  Caps() const = 0;
    // Frames only: record n frames at t[i] into out[i] on cl (host fences and presents them).
    virtual bool     Generate(ID3D12GraphicsCommandList* cl, const GenInputs& in, const float* t, uint32_t n,
                              ID3D12Resource* const* out) { return false; }
    // Sink: the backend is handed the host's sink factory instead of the real one, and the host's tag/present
    // calls are forwarded to the library; frames come back through the sink.
    virtual bool     AttachSink(IDXGIFactory* sinkFactory) { return false; }
    virtual void     SetGenerated(uint32_t n) = 0;   // multiplier change, no restart
    virtual void     Resize(uint32_t w, uint32_t h, DXGI_FORMAT fmt) = 0;
    virtual void     Shutdown() = 0;
};
```

The struct above is the early sketch, not the code. The code is `src/generator.h`, two classes:

- `IGenerator`: the narrow contract every backend implements. `Caps()` (`GenCaps`: name, `available`, reason, max generated
  frames, NVIDIA only or any GPU), `SetHost`, `AttachSink` (returns false unless a present-sink backend takes it),
  `Build` / `Rebuild` / `Drain` / `Stop` / `Shutdown`, and `AsPack()`, which returns the pack surface or null.
- `IPackGenerator`: the own generator's surface and only its (`src/generators/own.h`, class `OwnGenerator`, which
  implements both). The host copies the game's frame, motion and depth into the pack's buffers (`Buf(GenSlot)`) and drives
  passes: recorded into a command list of the host's (`PreparePass`, `RecordPass`, `RecordPassInto`: the D3D12 path) or
  started on a CUDA stream that signals a fence (`Launch`, `DoneFence`, `RingFrame`: the CUDA path).

The host (`Own` in `src/xefg_own.h`) owns a `std::unique_ptr<IGenerator>`, caches `AsPack()` once at `Create` and drives only
that. A generator without a pack surface cannot be driven yet, so `Create` refuses it.

## What is ready

- Ready: `own` behind `IGenerator` / `IPackGenerator`; the selection (above); `dlssg` and `intel` (present sink, see below); `fsr`
  registered as "not available yet" (`GenCaps` only) and falling back to `own`.
- Not ready: frames-only backends (`fsr`). The host only knows pack-layout buffers; a backend that takes and returns textures
  needs a texture in/out path in `CopyFrame` / `Show` / `PresentGen` next to them, and a `Generate(GenInputs, t[], out[])`
  entry on `IGenerator`.
- Ready for dlssg and intel: the present-sink route. A dlssg context is a separate kind of context at the XeFG entry points of
  `src/xefg_cuda.cpp` (next to the forwarding-to-Intel route: `FindDlssg(h)` in every entry point), not a `class Own` /
  `IPackGenerator`; `own` runs through exactly the code it ran through before. `intel` reuses `src/sink/` and the same kind of
  entry-point branch, with its own sink mode (spaced bursts); see "intel" below.
- Not ready: the frames-only shape (`fsr`), see above. Stories A3-A4 will shape it.

## Per backend, when it is built (stories A2-A4)

- **own** (`src/xefg_own.h`, D3D12 path): `GenBlock=` in f5low.ini (`XEFG_CUDA_GENBLOCK`): `auto` (default), `1` on, `0` off. On, a
  generation thread takes each game frame as it arrives and records its copy-in, every pass and cur -> prev at once on the generation
  lane (a direct queue unless `GenQueue=compute`), then releases a wait the game's queue got at its Present: the game's next frame starts after our
  passes, never alongside them, and a present only copies a frame that is already done. The game waits for the passes' GPU time only
  (NBA 2K27, RTX 5070 Ti, 6x: 4.3-4.8 ms after its frame is done; the stats line logs it). The present lane reads sets of its own
  (two, three with flip metering; each up to five frames at the interpolation size, about 90 MB at 1440p 6x), and the game is blocked
  only while nothing is queued for the presenter and the set is free, so the block never waits for the display. The log says once per
  context whether it is on and, if not, why. `auto` turns it on where f5low times every frame itself (no hardware flip metering: RTX 20/30/40, or `FlipMetering=0`). NBA
  2K27 at 6x, GPU at its limit, metering off: 26.8 -> 29.8-30.1 game fps, p99 frame gap 10.3 -> 7.7 ms, no late generated frames;
  with a 116 fps cap: the same rate, spread and latency, no late generated frames (off: 0-6 per 120 app frames).
  Not on by default with metering: there, with the automatic driver pacing, NBA 2K27 ran at 27.7 fps in some runs and sat at 14 in
  others (with `DriverPacing=0`: 30 every run). D3D12 path with our own swap chain and `Gate=0` only.
  `PresentPriority=normal` (diagnostic only, not for players) puts our present queue at normal priority instead of high.
- **own** (`src/xefg_own.h`, paths that present through `PresentReal`: the per-frame passes, the generation lane and GenBlock; not `Gate=1`):
  `LateGen=` in f5low.ini (`XEFG_CUDA_LATEGEN`): `auto` (default), `show`, `drop`, `early` and `compress` (experiments). `auto` leaves out a generated frame whose own GPU work
  did not finish in its wait (200 ms), and only where f5low times every frame itself (flip metering off for the context: RTX 20/30/40 or
  `FlipMetering=0`); with flip metering on it behaves as `show` (an RTX 50 whose flip-metering path was refused or is composed stays `show`; one whose driver path
  turned out unusable at start, so no metering ever happens, is treated as "off" and `auto` acts there too, with a log line). There is no one-step time rule in `auto`, but on a timed batch (not V-Sync, burst, flip-metered, or on
  the clock pacer) a generated frame is not presented (stale) when the game's NEXT frame is already finished on the GPU (read from the game's
  frame fence without waiting; a frame the game has not presented yet counts as not finished) and the presenter is at least half a step past the frame's slot (a frame that is only a hair late is still shown). A frame
  on time is never dropped, the real frame is never dropped, and the slot waits are those of `show`. A GPU timeout drops with or without V-Sync.
  Host tests: `tests/build_compress_late_test.ps1` (decisions, and a model of a jittered game with the same schedule rules).
  `LateGen=early` (experiment, same condition as `auto`) adds an early-out: once the game's next frame is finished, the frames of the batch
  still waiting for their slots - the real frame included - stop waiting and go out, no sooner than half a step after the last present that
  went out. It is not in `auto` because in this presenter the game's next frame is often finished while the current batch is still being
  shown (the presenter's queue holds a frame or two; under a frame cap the game's GPU work is done early), so it is not a sign of lateness:
  in a run with a cap it made the gaps worse. The wait sleeps on the fence and a timer and spins only the last 0.625 ms (up to 2 ms if the timer cannot be set). `show` presents every generated frame on any
  GPU. `drop` (an experiment) adds the time rule: it leaves out a generated frame that is late by more than a step instead of showing it
  (frames up to one step late are still shown), on every GPU. With `drop` a frame is dropped when its GPU work timed out, or a frame that at the moment of its present is more than one step past its time on its own schedule
  (the time before the clamp that keeps a late frame from bunching with the next, the step it was computed with). The time rule applies
  only where a frame's time means something: not with V-Sync, and not on a flip-metered or burst batch (its later presents never wait for
  their time): there a frame is dropped only after a GPU timeout, until a run with hardware flip metering says otherwise. Recovery after a
  game stutter can still drop frames that really are behind. The real frame is never dropped. A dropped frame is not presented (no swap
  chain wait, no token). Later frames are not moved earlier (the schedule sees the dropped frame's slot as the last present), the clock
  pacer catches up from it, the batch's out-of-band render start goes with the first present that does go out, and every fence the batch
  signals (consumed, game release, present-lane read, retire) still advances. Its copy into the swap chain's buffer is already submitted
  and is overwritten by the next present's. The presented-frame counts reported to the game (GetLastPresentStatus, XeLL) still say the
  full batch: they are decided at the game's Present. The stats line `LateGen=auto|drop|compress: N of G generated frames left out (M after a GPU wait ran out,
  S stale, K a batch's first ...), E presents released early` counts them (a dropped first frame is not in the first-frame time); the presenter's gap statistics measure from the
  last present that really went out; `PaceLog` marks them `flags=dropped` and an early release `flags=early` (tests/pacer_stats.py leaves them out of the gaps and reports
  `drop_pct`). The decision is `pacesched::DropLate` (host test: `tests/build_drop_late_test.ps1`). Run in NBA 2K27 with `FlipMetering=0`
  (desktop-composed, so inconclusive); not run with hardware flip metering. The time rule of `drop` stays an experiment until an A/B shows a win. Invalid values warn and become `auto`.
  `LateGen=compress` (experiment, same paths as `drop`, any GPU) squeezes a late batch instead of dropping from it: while the game's NEXT
  frame is already finished on the GPU, a present of a timed batch does not sleep for its slot but goes out as soon as at least half a step
  has passed since the last present that went out (the same lower limit the schedule's clamp keeps), so the batch's frames, its own frame
  included, keep their order and an even spacing and never bunch. A generated frame is dropped only when it is a whole game frame behind (the
  next frame and the one after it are both finished), or after a GPU timeout; the real frame is never dropped. A flip-metered, burst or V-Sync
  batch keeps the `show` rules (only a GPU timeout drops); with the next frame not finished it behaves as `show`. The stats line counts the
  early releases and `PaceLog` marks one `flags=compressed`. The decisions are `pacesched::CompressEarly`, `CompressAt` and `CompressDrop`.
  Not run in a game yet.
- **own** (`src/xefg_own.h`, same paths as `LateGen`; not `Gate=1`): `FixedPacing=` in f5low.ini (`XEFG_CUDA_FIXEDPACING`): `auto` (default), `display`, `timer`.
  It decides who spaces a batch's frames when the game asks for V-Sync. With `display` the display does: each present goes out as soon as it is
  ready. With `timer` f5low waits for each frame's time itself on the plain schedule (no flip-metering lead, no burst: the driver meters nothing under V-Sync),
  for real V-Sync presents only (sync interval 1 or more; a sync-0 present with other flags such as DO_NOT_WAIT is left alone, and without V-Sync
  nothing changes). `auto` (default) is `timer` for every V-Sync present on every GPU, because the driver never meters a V-Sync batch; with `Gate=1` it is
  `display` (the gate paces by itself). Why: on a VRR display below its top refresh rate a V-Sync present is shown as soon as it is ready,
  so leaving the spacing to the display gives uneven frames. The contributor who found this (sqmagellan, PR #16) measured displayed frames
  alternating 7.3 / 9.7 ms at 2x on a 120 Hz VRR laptop, which became a steady 8.3 ms (8.30-8.43) with the timer. On a 120 Hz fixed-refresh display
  with V-Sync forced (measured at 2x and 6x) the timer paced equal or smoother (2x: equal spread; 6x: spread 3.81 ms with `display` against 1.85 ms with the
  timer, the 9-17 refresh holds gone) and the display latency was about 3-8 ms lower (2x 17.7 against 14.5 ms, 6x 22.2 against 14.3 ms); repeated refreshes
  were the same and no frame was missed. Only the spacing changes: the `LateGen` time rules stay keyed on V-Sync, so a V-Sync batch still
  drops only after a GPU timeout. `FixedPacing=display` gives the old behaviour. The effective mode is logged at start; an invalid value warns and
  becomes `auto`; with `Gate=1` it is always `display` (logged). The decision is `pacesched::FixedTimer` (host test:
  `tests/build_fixed_pacing_test.ps1`).
- **own** (`src/xefg_own.h`, D3D12 path): a list of ours that fails to close is not executed (`Submit`). The first such failure turns generation
  off (log: `generation off: our GPU work could not be recorded - the game's frames pass through`) and tells XeLL generation is off; the game's own
  frames pass through. A frame whose own list fails to close is not presented at all (its swap chain buffer holds an older picture; presenting it
  ended in an access violation in the driver's Present in World of Warcraft); its fences, retire and statistics still run, so nothing waits on
  it. This covers the plain and the gated pass-through frame, the generated and real frames of the per-frame path (`Show`), the generation lane
  (`PresentGen`), GenBlock (`PresentAhead`) and the gate (`ShowGated`, `PresentGenGated`: the lane's `GateWait` and `LanePresent` are skipped
  together); on the CUDA path a generated frame whose own copy list is fine is still shown (its picture was made on the stream before). Frames
  not presented are counted and logged once a second while it goes on, with the total when presenting resumes, so a frozen picture shows in the
  log; generated frames skipped are counted apart (`stats: N generated frames left out after a failed list`) and booked on their schedule slot
  like a drop (`PaceLog` `flags=dropped`). The failed list is not retried on a timer, because a recording error repeats; generation comes back on
  only after a real swap chain change (a successful `ResizeBuffers`, which drains the presenter first; a new chain is a new context), not on a pack
  rebuild for a render-size change (dynamic resolution). Log `generation back on after the swap chain was rebuilt (n of 3)`: at most 3 times per
  context, after that generation stays off (logged). XeLL is told again each time.
  Test switch (debug only, logged loudly): `XEFG_CUDA_TESTCLOSEFAIL=<n>[,<every>]` (or `TestCloseFail=<n>[,<every>]` in f5low.ini) treats the n-th list
  close as failed and, with `every`, also every `every`-th close after it (repeated failures, the once-a-second "frames not presented" log, the 3-re-arm cap),
  to run this path in a game; the list is really closed and then left out. There is no host test for the Close path (it needs a device).
- **own** (`src/xefg_own.h`, D3D12 path): `DriverPacing=` in f5low.ini (`XEFG_CUDA_DRIVERPACING`): `0` off, `1` automatic, `2` always on; **the key absent means automatic** when the
  host says it handles the frame markers (OptiScaler 0.1.37 and newer call the export `f5lowHostRoutesMarkers` when they load the library,
  before any context exists; f5low reads that at each context's creation), else off - an explicit `1` or `2` on a host that did not say
  logs one warning and is honoured. The resolved mode and why are logged once per context (`DriverPacing resolved: ...`). Ignored with
  `Gate=1`. NVIDIA GPUs only, and the own generator only runs on those: a GPU with no CUDA device behind the adapter (not NVIDIA, or older than
  the kernels need) gets Intel's library from `D3D12CreateContext` on, so these settings never apply there. As a guard the context
  also checks that CUDA device when it resolves them (`have > 0`) and, without one, the signals, the burst, the mode and the `OobQueue` and
  `OobMarkers` keys are all off whatever was set. Measured in one game so far (NBA 2K27); not run on a non-NVIDIA GPU, needs OptiScaler 0.1.37 or newer (older versions take the async frame markers for the game's own Reflex calls; 0.1.37 also reads `xefgCudaDriverMultipliesReflexCap` to give Reflex the shown-frame cap undivided). It
  turns on the driver signals (NvAPI_D3D_SetReflexSync with the frame generation multiplier, in-band present markers on a second queue, out of
  band markers and queue notices) and the burst: while the driver flip-meters a batch, the presents after the batch's first are released
  at once on their virtual slots and the driver spaces the flips (the real swap chain then has 8 buffers and a frame latency of 2 at all times;
  the burst's presents take their latency tokens without blocking and pay back the ones they lacked; the game still sees the buffer count it asked for). Measured in one game so far (NBA 2K27). The low-level keys
  still work with `DriverPacing=0`: `DriverFg=1`, `DriverFgParts=` (1 Reflex Sync, 2 present markers, 4 out of band markers, 8 queue
  notices), `FlipBurst=1`, `OobQueue=`, `OobMarkers=1`, `AppJobs=`, `RetireWait=`, `FlipMetering=`, `FlipLeadUs=` (not used while the burst
  is on).
  `DriverPacing=2` runs the set always (while the batch is metered). `DriverPacing=1` runs it only while the GPU is the limit: the presenter
  measures the GPU's share of the app interval (how long after the game's Present call its GPU work finished, over the app interval,
  smoothed by 1/8; logged every 120 app frames as `GPU load`), turns the set on after the load has been 0.75 or more for 2 s and off after
  0.55 or less for 2 s, at most once per 10 s; V-Sync, no generated frames, no flip metering or a swap chain the game made turn it off at
  once. Measured in one game so far (NBA 2K27, PresentMon): at 4x with the GPU at its limit the set cuts sim-to-screen from about
  95-110 ms to 37-55 ms; at 6x with a 120 fps cap (the GPU idle part of the time) it gains nothing and spaces the frames less evenly.
  Note that `DriverPacing=1` used to mean "always on" and is now the automatic mode; `2` is what `1` meant before.
  In mode 1 nothing is sent while it is off: a capped session whose load stays under the enter threshold never sends a signal (it
  behaves as `DriverPacing=0` apart from the real swap chain, which has the 8 buffers and the waitable object from the start). Once the
  set has been armed, the queue notices stay as sent. A switch goes in an order where a frame is never held longer than it should be:
  on - the cap export (`xefgCudaDriverMultipliesReflexCap`) goes up first, the signals follow 30 app frames later; off - the signals and
  the burst stop and Reflex Sync gets multiplier 1 at once, the export goes down after 30 app frames and after the driver took the 1
  (a refused 1 is sent again each frame; after 120 refusals the export comes down anyway and the log says so). Eight refused Reflex
  Syncs in a row turn the automatic mode off for the session. A cause that makes the set ineligible (V-Sync, frame generation off, a
  swap chain the game made) acts at once; a history reset, the metering refilling or a one-batch dropout only after about 1 s without a
  break. In modes 2 and with the low-level keys the export goes up just before the first Reflex Sync with the multiplier, and comes
  down again if the driver refuses that send. `PacingFlipSec=N` (`XEFG_CUDA_PACINGFLIPSEC`, test only) flips the requested state every N seconds whatever the load.
- **intel** (built, `src/generators/intel.h`, `src/unlock/FamilyXeFG.h` + `UnlockXeFg.h`): Intel's libxess_fg makes the frames, our sink
  paces them. Present-sink shape, spaced mode. Any D3D12 GPU Intel's library runs on.
  - *Routing.* `Generator=intel` in `D3D12CreateContext` builds an `xintel::Ctx` (not `Own`). The handle is the library's own handle; every XeFG
    entry point of `xefg_cuda.cpp` calls the library f5low loaded for it for such a handle (`FORWARDH`; a proc it lacks is an error, never a fall-back), the other handles still go to the shared
    `Real()` library. **No fallback**: when the library cannot start (no libxess_fg found, the load failed, a failed rollback of the unlock, CreateContext refused),
    `f5low: generator intel not available (<reason>) - frame generation is off (no fallback to own)`, `f5lowGetStatus` 3
    `intel unavailable: <reason>`, `XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED_DEVICE`.
  - *Library.* No copies on disk. It is the SAME libxess_fg.dll the own generator reads (`RealLibraryPath` in `xefg_cuda.cpp`:
    `XEFG_CUDA_INTEL_LIBRARY`, next to f5low.dll, the folder above = OptiScaler's), loaded by full path and logged. A source that is f5low
    itself (our own path, or a module exporting `f5lowGetStatus`) is never loaded.
  - *Unlock.* `unlock/FamilyXeFG.h` (OptiScaler-NR's family, U1-U5 on libxess_fg, XL1 on libxell, structural locators) applied by
    `unlock/UnlockXeFg.h` right after f5low loaded the library and BEFORE the first XeFG call: Intel sizes every per-generated-frame buffer
    from U3 (its default interpolation ceiling) when a context is created, so a late patch leaves 3-slot buffers (evidence in the ai-os
    2026-11-03 study). Whether libxess_fg.dll was ALREADY loaded in the process before f5low is decided by handle (the process' module
    list before the load against the handle the load returns: 8.3 names, junctions and `\\?\` prefixes do not matter); then a context may exist
    and nothing is patched: Intel's own maximum, with the reason in the log. One exception: the module f5low's own forwarding (`Real()`)
    loaded itself, when no context was ever made through it, counts as f5low's own and is patched. **The patched module is shared:** it is THE
    module of that path, so a later loader in the process (the player switching OptiScaler's FG output to XeFG at run time) gets a library that
    reports 6x; the log line "module shared" says so when the unlock applies. All or none; an unknown build is refused with the failing site and the library then runs
    unpatched at its own maximum (on an RTX 5070 Ti with 1.3.4.95 and libxell 1.3.2.10 that is 2x: GetProperties says 1; with the
    unlock it says 5 = 6x). A failed rollback (a partially patched module) refuses the library outright: status 3. The count is 3 to 5.
    `F5LOW_INTEL_UNLOCK=0|off|false|no` turns it off (tests); `F5LOW_TEST_XEFG_SKIP=U4` leaves one site unpatched (tests). This patches
    inside Intel's DLLs in memory; nothing is written to disk.
  - *libxell.* libxess_fg does not import libxell: it calls `GetModuleHandleExA(0, "libxell.dll")` at run time, so it uses the libxell the
    process already has (OptiScaler's or the game's) = the one that made the XeLL context OptiScaler hands over. XL1 is patched in that
    module in memory (one log line says so; it only lifts libxell's refusal of generated-frame counts above 3; f5low takes a reference on it so
    it is not unloaded and loaded again unpatched). XL1 already holding exactly the byte this family writes (another component, e.g.
    OptiScaler's own MFG unlock on the shared libxell, lifted it) counts as applied ("already lifted by another component"); the same is
    never accepted for libxess_fg U1-U5. If no libxell.dll is loaded
    when the context is created, the one next to libxess_fg is loaded by full path. If the XL1 site is not found (or the libxell holds another count
    before), XL1 and the libxess_fg unlock are skipped together. Intel reports the generated frames to XeLL itself every frame, so
    `xefgCudaXellCountsRenderedOnly` stays 0.
  - *Sink.* `InitFromSwapChainDesc` hands Intel a `SinkFactory` (spaced mode); `SetEnabled` / `SetNumInterpolatedFrames` set the sink's burst
    (generated + 1; the factory remembers it, so a re-created chain starts with it). `InitFromSwapChain` (a chain the game made) cannot be sunk: the library presents on it itself (logged).
  - *Pacing policy.* `F5LOW_SINK_PACE=auto` (default; `SinkPace=` in f5low.ini), `schedule`, `burst` or `off`. Auto picks per burst size (logged:
    "N frames per application frame: pacing by ..."): the schedule at 2x, the burst spacing from 3x. Why (harness A/B, 1.3.4.95, RTX 5070 Ti,
    20 s): at 2x the schedule removes the burst-start jitter (2x/30 gap sd 0.69 -> 0.24, pm_sd 2.0 -> 0.5, late <= 1 %). From 3x the first
    generated frame of every burst is late (~3 ms, about one late frame per batch, 12-20 % of generated frames at 4x/6x at 60 fps) and gap sd /
    pm_sd are worse than the burst spacing. A wider lead cap (n steps; the lead rule reached 13-17 ms) did NOT remove it, and
    Intel's frames all arrive within ~1.5 ms of the game's Present, so the cause is probably the first frame's GPU completion behind the whole
    burst's work, not a short lead. Fixed leads (not clamped to a step any more; harness 2026-11-03, 20 s, d7387f9) did not remove it either: lead 6 ms / lead 9 ms
    at 4x/60 give late 1.1 % / 27 % with gap sd 1.14 / 0.79 (burst 0.19) and at 6x/60 late 15 % / 27 % with gap sd 1.5 (burst 0.13); jitter2 is
    the same picture (6x late 11 % / 23 %, gap sd 1.5 against 0.70). Only lead 6 at 4x/60 reaches late ~1 %, with a gap sd still six times
    the burst spacing's. A bigger lead costs latency and, past about one frame time, raises the late share (the frames wait behind the burst). Tests: `F5LOW_TEST_SINK_LEADCAP=wide`, `F5LOW_TEST_SINK_LEAD_MS=<ms>`, `SINK_TRACE3`; the sink log lists
    arrival offsets and late frames per burst frame j.
  - *Display-paced presents and `off`.* A present with V-Sync (sync interval > 0) or flags other than tearing is paced by the display, and the
    sink stands aside as the own generator does (`DisplayPaced` in xefg_own.h; `sink/release_rule.h` mirrors it): such a frame goes out as soon
    as its staging copy is queued, with no wait for a time, and it does not feed the lead rule (never "late"), the burst interval, the spacing
    or the schedule (no stamps are used while it lasts, and the stamp queue is capped at 8). When the state changes (V-Sync on or off) the
    burst and schedule state is reset and learned again; one log line per change (`sink: display-paced (V-Sync): frames go out as they come`,
    at most one per second). `SinkPace=off` does the same for every frame, V-Sync or not: pass-through, no burst spacing, no schedule, no
    stamps. It is the A/B switch for DLSS-G: on RTX 40/50 DLSS-G sets the driver's flip metering itself, so with `off` the display
    hardware spaces the flips and our timer is not a second pacer on the same chain. `off` is meant for `dlssg`: for `intel` it is mapped to `burst` (logged), because Intel presents its bursts back to back and nothing else spaces them.
    A `DXGI_PRESENT_TEST` present is forwarded to the real chain and never queued. A mixed stream (generated frames sync 0, the real frame
    sync 1) does not flip the state per frame: the new state must hold for burst + 1 frames in a row. Default stays `auto` until a game A/B decides.
  - *Schedule mode.* **schedule**: the sink releases a burst on the own
    generator's D3D12 schedule instead of its measured burst interval. The game side's Present is stamped: `GetSwapChainPtr` returns Intel's
    proxy chain behind a thin wrapper (`xintel::StampChain`; the call is forwarded untouched, every other method passes through; it holds its
    context weakly). This was the least invasive place that sees the game's own Present, and the stamp is the game's own timing, free of
    Intel's variable generation time. The stamps give the smoothed app interval (`pacesched::ReadyInterval`, the own pacer's rule) and each
    batch's base (`pacesched::NextBase`); the first frame of a burst (the sink's arrival-gap split) takes the newest stamp not later than its arrival (`pacesched::PickStamp`; older
    ones are dropped, so an extra stamp cannot shift the schedule). Frame j of a batch (generated 1..n, then the game's frame) is
    released at `base + pacelead::Offset(lead, step, j + 1)`, step = interval / (n + 1), the lead frozen per batch (`pacelead::Lead`). The
    Present waits for the frame's staging copy first (as the own generator's `PresentReal`): a generated frame whose copy ran past its time
    is "late" and feeds `Lead::Late`/`EndFrame` exactly as Own does. A frame past its time is presented on arrival and followed no
    sooner than half a step after the last (`pacesched::Bound`; no bunching). First frames (fewer than 6 stamps), no wrapper (the game's own
    chain from `InitFromSwapChain`), FG off (burst 1) and a changed burst size or resized chain fall back to / restart from the burst
    spacing; a short burst (a menu) is released on its planned time for frame 0 and as it comes after. dlssg is unchanged (burst spacing).
    The pieces shared with the own generator are in `src/pace_sched.h` (and `pace_lead.h`). Base: the app frame's GPU-ready stamp as in Own (`SinkGpuStamps=1`,
    default; `0` takes the CPU time of the Present for an A/B). `AppPresent` signals a fence of the sink's own on the application's queue (the
    queue the host gave `InitFromDesc`, passed with `SinkFactory::SetStampQueue`, as Own's `appFence`; NOT the queue the library made its
    chain with: Intel presents on a queue of its own, where a signal would only mean "Intel finished the frame before"; both queues are
    logged once per chain, `sink: chain made on library queue ...`; no application queue or another device: CPU stamps, counted; a
    queue `Signal`, nothing waits on the game's thread) and a
    watcher thread (as Own's) takes the time the fence completed. The pairing of a burst with a Present stays by the CPU time of the Present
    (`pacesched::PickStampBy`; a GPU time can be later than the burst's arrival, because the library hands over its first generated frame
    before the GPU finished the game's frame), and the base is read when the pacer thread reaches the batch's first frame (`ResolveBatch`),
    waiting at most two app frame intervals (4..50 ms) for a GPU time that is not there yet. No GPU time (device removed, the wait
    ran out): counted as a miss ("schedule bases" line of the sink statistics, with the lag and how far the GPU stamp trails the Present), and
    the base is drawn (`NextBase`) towards the Present's CPU time moved by the smoothed GPU-minus-CPU offset of the GPU-stamped batches (`pacesched::GpuBase`), not the raw CPU time, which sits a GPU latency off the GPU
    stamps and made the base jump there and back; the CPU time is the base only before the first GPU stamp, after a reset, with no
    application queue / `SinkGpuStamps=0`, or after 3 misses in a row. The watcher sleeps until a value is signalled. Precision: the time is a thread's wake-up after the fence completed (tens of microseconds to ~1 ms late), and a
    GPU more than a frame behind stamps several frames at one wake-up (those are late, never early). Lag (`pacesched::Lag`, `MaxLag=`,
    default 0.5 app frames, 0 = none): the base runs behind the GPU stamp by as much as generated frames came out late lately, as Own's
    `paceLag` (raised at once to the most a frame was late on top of the lag its batch was scheduled with, 0.98 per batch down, capped at
    MaxLag app frames). Lead and lag: base = stamp + lag, frame j at base + Offset(lead, step, j + 1); the lag moves the batch later, the lead
    earlier by (step - lead). Own uses the lead on its D3D12 path and the lag on its CUDA path, never both; the sink has both, the lead
    first and the lag as overflow: a late frame raises the lag only when `PaceLead` is off or the batch's lead was already at its cap (a
    step), because raising both for one late frame overshot by 1-3 ms. The lag falls 2 % per arriving batch and is reset with the
    schedule (`MaxLag=0` or `PaceLead=off` take either out). The defaults (`SinkGpuStamps` on, this lag rule) are not game-tested yet: a game
    A/B is pending. `kAutoMaxBurst` is unchanged: `SinkPace=schedule` at 3x-6x uses
    the GPU stamps and the lag, the A/B decides whether Auto may follow. Only our own GPU wait counts as
    late for the lead (a frame that arrived after its time is presented on arrival and does not raise it). After a late frame the lead
    stays raised for up to 128 application frames (`pacelead::kWindow`) and eases down by 1/16 per frame (the own generator and the pacer API give
    `EndFrame` the app's interval and hold it for 2 s, `kHoldMs`, at most 128 frames; the sink does not), so a menu (short bursts) that
    follows keeps the higher lead's latency for a few seconds. A Present with `DXGI_PRESENT_TEST` is neither stamped nor sampled.
  - *Tests.* `tests/build_mfgunlock_tests.ps1` builds `xefg_unlock_test.exe <libxess_fg.dll> <libxell.dll>` (sites found once, Locate changes
    nothing, Apply changes exactly the planned bytes); the harness: `repro_test` with `F5LOW_GENERATOR=intel REPRO_INTERP=n XEFG_CUDA_INTEL_LIBRARY=<OptiScaler-style folder>\libxess_fg.dll F5LOW_SINK_STATS=1 SINK_PROBE=1 REPRO_BAR=1 REPRO_FRONT=1 XEFG_CUDA_LOG=1` and Intel's libxell.dll as the second argument
    (Intel's library wants an XeLL context before the swap chain is made); `SINK_PROBE_DUMP=1` also logs the bar's x per frame shown.
- **dlssg** (built, `src/generators/dlssg.h`, `dlssg_files.h`): NVIDIA DLSS-G through Streamline's public API. Sink shape.
  - *Routing.* `Generator=dlssg` in `D3D12CreateContext` builds a `DlssgGenerator` (an `IGenerator`: `Caps()` = name, available,
    reason, `maxGenerated` (5 on every tier), `presentsItself = true`, `anyGpu = false`). Not available below RTX 20 (sm < 75) or without an
    NVIDIA GPU (`DLSS-G needs RTX 20 or newer`), without a usable Streamline, when the unlock does not recognise the DLSS-G build, or when
    `slInit` / DLSS-G fail to load: one log line, the reason in `f5lowGetStatus` (status 3) and an error from CreateContext; nothing else
    runs. Otherwise the context is an `xdlssg::Ctx` (not `Own`); `f5lowGetStatus`
    says 1 with `dlssg generator (...)`. `XEFG_CUDA_FORWARD` wins over everything. `xefgSwapChainGetProperties` reports
    `numFramesToGenerateMax` as read from Streamline at create (5 on an RTX 5070 Ti with NVIDIA 310.9: native, nothing patched; 5 after the
    unlock on the other tiers).
  - *Streamline.* One per process, loaded from a private renamed copy so the game's own Streamline and its upscaler are never
    touched (a build with the original names broke the game's upscaler in NBA 2K27: OptiScaler hooks every module named like
    `sl.interposer.dll` / `sl.common.dll` / ..., one set of originals per process). Search order, first folder with a complete set:
    `F5LOW_STREAMLINE_DIR` (OptiScaler passes its Streamline folder), `DlssgPath=` (f5low.ini) / `XEFG_CUDA_DLSSGPATH`,
    `<f5low.dll folder>\..\streamline` and `..\Streamline` (`OptiScaler\plugins\f5low.dll` -> `OptiScaler\streamline`). A folder with
    the plain names (`sl.interposer.dll`, `sl.common.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlssg.dll`) is copied
    byte for byte under the renamed names (`xefg_slinterposer.dll`, `sl.xefg_common.dll`, `sl.xefg_dlss_g.dll`, `sl.xefg_reflex.dll`,
    `sl.xefg_pcl.dll`, `nvngx_dlssg.dll` unchanged) into `<f5low.dll folder>\f5low_streamline\`, with a manifest of the SHA-256 of
    each source: a changed source is copied again, a deleted or altered copy is made again, an unchanged one is not touched; files are
    written under a temporary name and moved into place. A folder that already has the renamed files is used as it is, but only if
    no plain-named `sl.*.dll` sits next to them (Streamline's plugin scan would load it). Plain-named files are never loaded.
  - *Own nvngx_dlssg only.* DLSS-G must run on the private `nvngx_dlssg.dll` in `f5low_streamline\`, never on a game's own copy (a game
    shipping Streamline 2.11.1 with nvngx_dlssg 310.6 had the GPU fault at level load when DLSS-G ran on it). On every GPU tier f5low
    loads its copy by full path before `slInit` (a different nvngx_dlssg already in the process is logged with both paths and versions).
    After DLSS-G is up it checks that no other `nvngx_dlssg*` module is loaded and that a bare-name lookup resolves to ours; otherwise
    `dlssg` is refused like any other dlssg error (status 3, no fallback): `a different nvngx_dlssg.dll (<path>, <version>) is loaded in the
    game: DLSS-G would run on it`. A driver-downloaded copy under `NGX\models\dlssg\` counts as foreign too. The check also runs when DLSS-G is first switched on and
    a few presents later (NGX may load its module late); a foreign copy found then switches DLSS-G off, with the reason in the log and
    `f5lowGetStatus`. A foreign copy already in the process before ours loads is refused before `slInit`. `F5LOW_DLSSG_ALLOW_FOREIGN=1`
    (environment only; OptiScaler sets it when the player keeps the game's DLSS-G) turns the refusal into a log line. OptiScaler only
    allows the private copy under `<plugins>\f5low_streamline`, so a Streamline folder used as-is through `F5LOW_STREAMLINE_DIR` or
    `DlssgPath` outside it gets blocked when OptiScaler's F5Low DLSS-G block is on. Rule:
    `src/generators/dlssg_own.h`, test `tests\dlssg_own_test.cpp`.
  - *Early load.* OptiScaler calls `uint32_t f5lowPrepareDlssg()` (cdecl export) right after loading f5low.dll when the generator is DLSS-G:
    it makes the private copy and loads our `nvngx_dlssg.dll` before the game's Streamline asks NGX (NGX marks DLSS-G unavailable
    process-wide otherwise). File I/O and LoadLibrary only, safe under the loader lock; returns 1 when loaded, 0 (logged) otherwise. The
    module is NOT unlock-patched there (the RTX 20-40 tier needs the CUDA device behind the game's D3D12 device, known only at context
    time), so on RTX 20-40 the game's own DLSS-G must stay off while F5Low DLSS-G is on.
  - *Pacing.* The host's own pacer (`Own`: clock, gate, flip metering) is not involved. DLSS-G makes the frames (it presents from a
    thread of its own, with the driver's flip metering) and our sink paces them per `SinkPace` (as for `intel`): the game's Presents
    are stamped (the thin wrapper chain), and with `auto` the frames go out on the schedule at 2x (`kAutoMaxBurst`) and by the smoothed
    burst interval above; `schedule` / `burst` force one. `SetBurst(n + 1)` follows what DLSS-G really runs: a frame without inputs is
    burst 1 (out on arrival). Logged once per context: `dlssg: DLSS-G makes the frames, our sink paces them (SinkPace auto|schedule|burst|off)`.
  - *Latency.* Reflex is required and PCL present markers around the game's `Present` (a thin wrapper chain sets them). The driver
    multiplies a Reflex interval by DLSS-G's multiplier, so a shown-frame cap through Reflex must not be divided again: OptiScaler
    asks `xefgCudaDriverMultipliesReflexCap()` (below). XeLL is not used by this generator.
  - *Inputs.* Motion vectors, depth, HUD-less colour and UI are tagged (typeless formats as typed ones in the DLSS-G options), XeFG's
    camera becomes `sl::Constants`, the XeFG frame id is Streamline's frame index. A frame presented without new constants (a game
    in its menu) is shown alone (`eRetainResourcesWhenOff`). DLSS-G generates only while its window is the foreground one.
  - *Switching.* `own` <-> `dlssg` without a restart: destroy the context, change `F5LOW_GENERATOR` / the ini, create again
    (`repro_test` `REPRO_RECREATE_AT` + `REPRO_RECREATE_GEN`); Streamline stays loaded for the life of the process.
  - *Tests.* `tests\repro_test.cpp` with `REPRO_BAR=1 REPRO_FRONT=1 REPRO_FPS=30 F5LOW_SINK_STATS=1 SINK_PROBE=1 XEFG_CUDA_LOG=1` (the
    DLL logs the sink's gaps, copy time and the moving bar's steps to f5low.log when the context is destroyed); `tests\dlssg_spike.cpp`
    (`build_dlssg_spike.ps1`) is the same check without the DLL. The exe and the NVIDIA files stay outside the repo.
  - *The unlock (RTX 20/30/40, `src/unlock/`).* OptiScaler's built-in MFG unlock, ported (the headers are the ones of OptiScaler-NR
    `OptiScaler/framegen/mfgunlock` at 745e49431, each file says what differs) and applied to f5low's PRIVATE copy only, in memory, before
    `slInit`: f5low loads `<f5low_streamline>\nvngx_dlssg.dll` and `sl.xefg_dlss_g.dll` itself, by full path, and patches those two module
    handles; Streamline's own load of the same paths gets the same handles (logged). The game's own DLSS-G modules (any other handle of
    those base names) are listed in the log and never touched. Nothing is written to disk. The tier comes from the GPU's compute capability
    (`F5LOW_TEST_GPU_SM=NN` in tests picks any tier on any card, and forces the families the way OptiScaler's RTX 20/30 "On" mode does):

    | GPU | tier | what is patched in our copy |
    |---|---|---|
    | RTX 50 and newer (sm >= 100) | none | nothing: DLSS-G generates up to 5 natively |
    | RTX 40 (sm 89) | Ada | the advertise and validate gates of nvngx_dlssg, the sl.dlss_g frame-count clamp and flip metering, the Ada midpoint fix in the kernel containers |
    | RTX 30 (sm 80-88) | Ampere | the Ada set minus the midpoint fix, plus the architecture the module reports (`NVSDK_NGX_GetGPUArchitecture` and the three `*_GetFeatureRequirements` minimums) and every kernel container retargeted to sm_86 |
    | RTX 20 (sm 75-79) | Turing | the Ampere architecture sites with Turing's value, and the kernels rewritten to sm_75 PTX text as they are loaded (CUDA module-load hook, below) |

    All sites are found structurally (unwind functions, export names, instruction shapes; no addresses, no NVIDIA bytes in this repo) and
    the transaction is all or none across both modules: if a family does not locate (an unknown nvngx_dlssg or sl.dlss_g build), nothing is
    written and the context fails with `this DLSS-G build is not recognised by the unlock: <family>` (status 3, no fallback); on RTX 50
    nothing is located or patched at all. After the unlock `numFramesToGenerateMax` is 5 (6x) on every tier. Log lines start with `unlock:`.
    The RTX 20 hook is a small inline hook of our own on nvcuda's `cuModuleLoadData`, `cuModuleLoadFatBinary`, `cuModuleLoadDataEx` and
    `cuLibraryLoadData` (it follows nvcuda's export stubs to the functions behind them, which is what `cuGetProcAddress` hands out); it
    rewrites a load only when the container lies inside OUR nvngx_dlssg, everything else passes through to the real function. It is
    refused (status 3) on a driver whose functions have a prologue it cannot copy. Tests: `tests/build_mfgunlock_tests.ps1`
    (`mfgunlock_core_smoke` on synthetic images, `mfgunlock_check`, `mfgunlock_fatbin_refs`, `mfgunlock_turing_probe` and `unlock_hook_probe` on
    the player's own `nvngx_dlssg.dll` / `sl.dlss_g.dll`, passed as arguments and never copied into the repo).
  - *The NVAPI kernel path (RTX 20/30, `src/unlock/NvapiKernels.h`, `NvapiFatbin.h`).* DLSS-G makes no CUDA calls: it creates its ~80 kernels
    through NVAPI (`nvapi_QueryInterface` id 0xAD1A677D, device + image + size) and launches them as D3D12 compute work. Every image is a CUDA
    fatbin container with PTX for Ada/Blackwell, which an RTX 20/30 driver cannot use (the CUDA module-load hook above never fires). Nothing
    global is hooked: our private nvngx_dlssg and sl.dlss_g import `GetProcAddress` from kernel32 (read from their import tables), and the
    slot of THOSE TWO modules is pointed at a function that answers the name `nvapi_QueryInterface` with a filter; the filter returns the real
    answer for every id except 0xAD1A677D, where it returns a wrapper. So nvapi_QueryInterface itself is never patched (OptiScaler Detours-hooks
    it: a code patch of ours would clash), no other caller is touched, and no caller check is needed. The wrapper replaces the container by a
    new one with a single, uncompressed PTX image for the card, built from the shipped one's own headers: RTX 30 the source PTX with
    `.target sm_86`, RTX 20 the same through the sm_75 rewrite of `PtxTuring.h`. The source is the Blackwell PTX when the container has one,
    else the Ada PTX, or the sm_86 PTX the Ampere family already retargeted in memory. A container that cannot be rewritten, or that the driver
    refuses, goes to the real create as shipped (counted; the first reason is logged); the create is repeated only when the first call
    returned an error without writing the output handle. The new containers stay alive for the process. The hook is placed before the patches
    are applied and a failure to place it fails the unlock like the CUDA loaders do (status 3); f5low.dll is pinned. RTX 40 and newer: no hook
    (`F5LOW_NVAPI_COUNT=1` installs it count-only, for tests; `F5LOW_NVAPI_DISABLE=1` leaves it out, `F5LOW_TEST_E9_QI=1` first puts a
    Detours-style E9 hook on nvapi_QueryInterface). One log line at the end: `dlssg kernels: <tier> path, N of M retargeted|rewritten, K passed
    through, F failed (<first reason>), ..., took X ms` (the driver's JIT happens inside the create, so X is mostly JIT: a second start is
    faster through the driver's cache), or `hook installed, 0 kernel creations seen`. Test without a GPU: `tests/build_nvapi_fatbin_test.ps1`
    (synthetic containers, the create flow with a fake driver call).
  - *Credits.* The sl.dlss_g frame-count clamp and software-pacing approach is adapted from KleberMotta/OptiScaler-DLSS5-MFG-RTX40 (MIT, from
    the RenoDX MFG Unlock addon by Dreamt and mavismmg): the notice is in `licenses/MFGUnlock_LICENSE.txt`.
  - *Later.* Story 2b: kernels tuned for RTX 20/30; story 3: tester proof on real RTX 40/30/20 cards; story 4: OptiScaler side (generator
    choice, Reflex cap, Streamline hand-over). Nothing NVIDIA-derived is ever written to disk or committed (`tools/audit.py` has an `nvidia`
    rule).
- **fsr**: FidelityFX FG from the DLLs OptiScaler ships (path from OptiScaler). Frames-only shape through the
  dispatch (`outputs[]`, `numGeneratedFrames`, `frameID` +1 each frame); the sink shape only if the dispatch path
  turns out unusable on its own. Opens F5Low on AMD and Intel GPUs.

## Frames only API

`include/f5low_frames.h` (six exports of f5low.dll, `f5lowFramesCreate` / `BuildStatus` / `Generate` / `Resize` / `Destroy` / `LastError`; the header is the
contract) is the frames-only shape for the own generator: no swap chain, no presenter, no pacing. The host (a Vulkan output, a test) owns presenting and
pacing and hands over one app frame at a time; f5low writes the 1 to 5 in-between frames into textures the host gives, on the host's D3D12 device.
`src/frames_only.h` (`FramesCtx`) is the context; the exports are at the end of `src/xefg_cuda.cpp`.

- **Pack and GPU**: the same as the XeFG API. The pack is built in memory on the pack thread from the player's libxess_fg.dll (`XEFG_CUDA_INTEL_LIBRARY`
  and the other places `RealLibraryPath` looks); a context builds its generator on a background thread of its own once the pack is ready, for the display
  size and render size of `F5LowFramesCreateInfo`. Until then `Generate` returns `NOT_READY` (history dropped) after passing the fences. A GPU
  without a CUDA device behind its adapter (not NVIDIA), or older than the kernels need, is refused by `Create` (`ERROR_UNSUPPORTED`); a libxess_fg we
  do not know ends in `BuildStatus` = `ERROR_BUILD`. There is no forwarding to Intel's library here, and no `intel` / `dlssg` generator.
- **Queue**: the context makes one queue of its own on the host's device (direct, high priority; `F5LOW_FRAMES_QUEUE=compute` makes it a compute queue:
  a test knob, the passes and copies need nothing graphics). Direct is the default because it is what the own generator's lists run on by default
  everywhere else (`GenQueue` off/direct); both pass `tests\frames_only_test.cpp`. All the work of an app frame is on that queue, in order, so
  nothing needs a barrier between lists; the host's queues are untouched.
- **Fences**: `Generate` makes the queue wait on `readyFence`, records and submits the copy-in list, signals `consumedFence` right after it (the
  inputs are copied into the pack's own buffers, the host may overwrite them), then one list per generated frame (the pass, then the frame copied into
  `targets[k]`), signals `doneFence`, then a last list copies cur -> prev. `consumedFence` / `doneFence` are signalled on every return except a null
  pointer, also for `NOT_READY` and errors, so a host can always wait on them. `Generate` waits for the GPU only to rebuild: when the context's 16
  command allocators are still in flight (the host runs ahead; a frame needs count + 2) it returns `NOT_READY` without recording (history dropped).
  It makes all `count` generated frames or none (t = (k + 1) / (count + 1)); a pack without per-pass patches refuses count > 1.
- **Shared with the XeFG path** (factored out of `class Own` in `src/xefg_own.h`; the XeFG path records the same commands in the same order, checked
  bit for bit with `XEFG_CUDA_DUMP` runs of `tests\repro_test.cpp`): `CopyPitched` (texture <-> pitched pack buffer), `RecordCopyToPrev`,
  `MakeConvertPipeline` and `RecordConvert` (the motion / depth format conversion, `xefg_convert.hlsl`). The generator itself is `OwnGenerator`
  (`PreparePass`, `RecordPassInto`, `SwapInputsBgra`), built the first time for the context's sizes through `GenBuild::firstSizes`.
- **Inputs**: motion R16G16_FLOAT as it is, the other formats of `src/xefg_formats.h` through the conversion; depth likewise (a region of a depth-stencil
  texture through the conversion). Motion and depth go straight into the pack's buffers, no staging set (the context's queue is their only user).
  `hudless` is ignored (mode 1, one log line) unless the host sets `F5LOW_FRAMES_FLAG_UI_COMPOSITION` at create / resize and the pack has the UI inputs: then it
  makes UI mode 4 (hudless interpolated, the finished picture as the output layer's back buffer). Only for a host whose HUD-less colour is the finished
  picture minus the UI alone (anything applied after the capture puts the whole picture in the mask). `depthInverted`, `motionJittered` and the motion size pick the pack's variant and size: a frame with other values rebuilds
  the generator (about 0.2 s; that `Generate` waits for the GPU and makes no frames). The render size is baked into the pack's kernels and buffers, so a
  smaller motion area is another pack, not a sub-rect of a bigger one; it must not exceed the display size. The camera fields are not used (the XeFG
  path does not use them either).
- **History**: the first frame, `reset = 1`, a `frameId` that is not the last one + 1, a rebuild, `NOT_READY` and `Resize` take the frame as history and
  generate nothing (`generated` 0, result OK).
- **Test**: `tests\build_frames_only_test.ps1`, then `build\frames_only_test.exe build\f5low.dll` (needs an NVIDIA GPU and the player's libxess_fg.dll):
  a moving bar, counts 1 and 3, positions within 1 px, fences, an argument error, a frame gap, `Resize`. `FRAMES_DEBUG=1` runs it under the debug layer.

### Pacer export (`include/f5low_pacer.h`)

A host that presents itself (OptiScaler's Vulkan output) must space the generated frames. Instead of its own `interval / (n + 1)`, it calls the pacer
of f5low, a CPU-only C API (`f5lowPacerCreate` / `FrameArrived` / `Target` / `Stale` / `MeterResult` / `Presented` / `BatchDone` / `GetInfo`, plus
`f5lowPacerNowTicks`, `WaitUntil`, `TimerRaise`) with no D3D12, DXGI or Vulkan types. It is the same code the D3D12 presenter runs: `src/pace_api.h`
(`pacecore::Pacer`) keeps the presenter's pacing state and calls the shared functions in `src/pace_sched.h`, `pace_lead.h`, `oob_driver.h` and
`pace_wait.h`, which `xefg_own.h` (class `Own`) calls too (`ReadyMs`, `NextScheduleBase`, `StepTicks`, `ScheduleTarget`, `BatchTarget`, `ObserveBatch`,
`FlipSkip`, `FlipBatchMs`, `FlipLeadTicks`, `LoadEma`, `WaitUntilQpc`, `RaiseTimer`). A fix to one of them reaches the Vulkan host with the DLL.
The settings are the D3D12 context's: `FlipMetering=` (`XEFG_CUDA_FLIPMETERING`), `DriverPacing=`, `FlipBurst=`, `PaceLead=`, `FlipLeadUs=`, `FixedPacing=`.
`f5lowFramesGpuSm(context)` gives the `gpuSm` the pacer's flip metering decision needs (`FlipMetering=auto`: on from sm_100, RTX 50).

| D3D12 presenter | Pacer call |
|---|---|
| `Pick`: ready-to-ready time into `ReadyInterval` (eased 1/10, raised at once after two slow frames, lowered after three fast ones), `ClockObserve`, `NextBase` (a clock of its own, drawn a fifth towards the ready stamp), the GPU load share | `FrameArrived(arriveTicks, readyTicks, generated, displayPaced)` |
| `Submit`: the step (`interval / (n + 1)`), the lead frozen for the batch (`pacelead::Lead`, none under V-Sync) | the returned `F5LowPacerBatch` (`baseTicks`, `stepTicks`, `leadTicks`) |
| `MeterBatch`: flip metering per batch (not generating / V-Sync / refused / more than 8 frames / fewer than 24 frames of known frame time: no), the batch time (growth limited to 1/8 per batch) | `meterWanted`, `numFramesPerBatch`, `batchMs`; the driver's answer to `MeterResult` (8 refusals in a row: off for the context) |
| `Target(f, k)` = `Bound(base + Offset(lead, step, k))`, half a step to two steps after the last present | `Target(batch, k)` -> `targetTicks` |
| `PresentReal`: sleep to the target less the flip lead (metered frames after the first go `FlipLeadUs` early, at most 0.45 of a step); the burst (metered, `DriverPacing`'s load rule) is not waited for | `releaseTicks` (0: do not sleep), flags `BURST`, `METERED`, `PACED` |
| `PresentReal` `LateGen=auto` stale rule (no flip metering): not presented when the game's next frame is done and the slot is half a step past | `Stale(batch, k, nowTicks, nextGameFrameDone)` |
| `PresentReal` tail: `lastAnyPresent = lastShown = t`; a dropped frame keeps its slot; `Show`: a generated frame whose own GPU work came out late raises the lead; `Lead::EndFrame` | `Presented(batch, k, presentTicks, gpuDoneTicks, flags)`, `BatchDone` |
| `WaitUntil` (high-resolution timer, then a spin), `SetTimerRaised` (1 ms system timer while generating) | `f5lowPacerWaitUntil`, `f5lowPacerTimerRaise` |

Create flags: `F5LOW_PACER_FLAG_HOST_CAN_METER` (without it no metering, as D3D12 without `SetFlipConfig`) and `F5LOW_PACER_FLAG_BURST_CAPABLE` (D3D12's
`BurstCapable()`; the burst also needs `DriverPacing` / `FlipBurst`); both default off. Every struct carries `structSize`; `f5lowPacerMeterResult` takes the driver's
answer (Vulkan: `presentConfigFeedback != 0` or a stripped extension is a refusal). The header has the full call order.

Not expressible host-agnostically, so not in the pacer (the host does these with its own objects): waiting for a frame's GPU work (`WaitGpu`, the
`gpuOk` timeout drop of `LateGen`), the swap chain's frame latency token and its debt (`tokenDebt`, the DXGI waitable object), `GenBlock` and the
generation lane's queue waits (`BlockDone`, `blockFence`, `aheadRead`), `Consumed`/`retireFence`, the NVAPI calls themselves (`SetFlipConfig`,
Reflex Sync with the multiplier, out of band markers; the host uses `VK_NV_present_metering` with `numFramesPerBatch` / `batchMs`), XeLL, and the
`DriverPacing=1` arming machine (`PacingMachine`: its settle frames exist for OptiScaler's cap export and Reflex Sync, so on the pacer the load rule
switches `burstNow` directly). The refresh rate and the VRR flag are accepted but not read: the D3D12 presenter's pacing does not read them either.
`LateGen=drop` / `compress` / `early` (experiments) and the clock pacer (`Pacer=clock`, CUDA path) are not exported. The median interval mode of
`feat/pacer-round2` is not in this branch, so it is not here either; when it lands in `ReadyInterval` the pacer has it with no change.
Host test: `tests\build_pacer_api_test.ps1 [-Dll build\f5low.dll]` (`tests\pacer_api_test.cpp`): synthetic timelines at 2X to 6X compared to a model of the
presenter built from the same functions, evenness and ordering checks, the metering decision and plan, and (with the DLL) the exports.

## Not in the interface on purpose

- Vulkan: the swap chain API stays D3D12 (D3D11 games reach it through OptiScaler's bridge); a host that presents itself, such as a Vulkan output, uses the swapchain-less "Frames only API" above.
- Upscaling: generators never upscale; OptiScaler does that before the frame reaches the host.

## Capture mode

`include/f5low_capture.h`: a host that wants the frames Intel XeFG (`Generator=intel`) or DLSS-G (`Generator=dlssg`) make as
textures, not on screen (a video player that presents by itself). Both libraries insist on presenting, so this is the present sink
(`src/sink/`) with another end: no real-chain Present, no pacing, no sleeps.

1. `LoadLibrary("f5low.dll")`, `f5lowCaptureSet(&info)` with the callback, **before** the swap chain is made.
   While it is set, only that succeeds: another generator, `InitFromSwapChain` or a chain that is not on the sink fails with
   `XEFG_SWAPCHAIN_RESULT_ERROR_UNSUPPORTED` (the frames API is not touched).
2. Drive the XeFG API as ever (create, `InitFromSwapChainDesc` on a window of its own, tags, frame constants, `SetPresentId`,
   `Present`). One `Present` = one batch: the generated frames in order, then the source frame.
3. In the callback: make the own queue `Wait(readyFence, readyValue)`, copy or use the texture (state `COMMON`), signal a fence
   of the host's and return it in `F5LowCaptureRelease` (zeroed = done already). Show by `sequence`; place a frame at
   `index / count` of the way from the source frame before to `sourceFrame`. `kind` UNKNOWN: f5low could not tell (the first
   frames after a history reset, when the library makes fewer than announced; `sourceFrame` is set for that Present and not
   for the one after it, whose frames may be the late ones). `sourceFrame` is the `SetPresentId` id.
4. Before letting go: `f5lowCaptureSet(nullptr)` or `xefgSwapChainDestroy` end the calls; `f5lowCaptureGetStats` has the losses.

A `Present` that returns an error means the chain gave up, lost the device or is being destroyed: a texture the host still holds may
be drawn over by a library that goes on anyway.

A window takes one flip-model swap chain, so the player's own chain needs another window than the capture chain's. Intel: a hidden
window works. DLSS-G: it generated only with the chain's window in front (the header). A batch is known by the host's `Present`
call: that call returns once the library's frames of it reached the sink (`capture.h`, `Feed`), with a 50 ms bound when the
library makes fewer than it said. After a batch of another size, and after generation went on / off or the count changed (the
sink's `SetBurst`), the next one is "out of step" (all UNKNOWN, waits until the missing frames have come or 50 ms of nothing), so
a late frame is not credited to another source frame. Not caught: a library that stands still for more than 50 ms in two
Presents in a row, and one that presents more than it said, with no change, only after that Present returned.

`maxHeld` (how many textures the host can keep, releasing the oldest on the next callback): DLSS-G `BufferCount - 2`, since a
generated frame is handed over once its successor arrived; Intel `12 - batch - 1`, since a batch is handed over once it is in.

Tests: `tests/build_capture_sink_test.ps1` (CI: order, reuse, slow host, shutdown, WARP); `capture_sink_test.exe --gpu ...` (a
moving bar through the real library, top of the .cpp).

## Motion and depth formats

Which DXGI formats the tagged motion vectors and depth may have, **measured** against Intel's library (libxess_fg 1.3.4.95 with
libxell 1.3.2.10, through f5low's `intel` generator), not read from its guide ("R16G16_FLOAT or similar", "any depth format").
A game log (Enshrouded through OptiScaler's Vulkan bridge) tagged R16G16_SNORM: Intel generated, the own generator
ignored the tag, generated nothing and still told XeLL "frame generation on" (the game's frame rate fell by about half).

*Probe.* `tests\repro_test.cpp` with `REPRO_MVFMT=<DXGI format number>` / `REPRO_DEPTHFMT=<n>`: the texture is made and filled in
that format, the value encoded the way a typed read decodes it. The moving bar of `REPRO_BAR=1` has motion -8 px, so the encoded
sample times the motion scale tagged in the frame constants is -8: floats hold -8 (scale 1), a normalized format holds +-0.5 with
scale 16 (negative for the unsigned ones, which cannot hold a minus; `REPRO_MVSCALE=8` makes it +-1.0, exact in every encoding), an
integer format holds -8 (or 8 with scale -1). Run: `F5LOW_GENERATOR=intel XEFG_CUDA_INTEL_LIBRARY=<libxess_fg.dll> REPRO_FRONT=1
REPRO_BAR=1 REPRO_OFF=60 REPRO_ON=200 REPRO_INTERP=2 REPRO_HIST=1 REPRO_LOGLEVEL=0 F5LOW_SINK_STATS=1 SINK_PROBE=1 XEFG_CUDA_LOG=1
repro_test.exe f5low.dll libxell.dll` (no PresentMon). What it records: Intel's `TagFrameResource` result, everything its logging
callback says at debug level, `GetLastPresentStatus` (frames presented, generation on) and the sink probe's steps between the shown
frames: 4 px per shown frame everywhere in the baseline run (repro_test's own inputs: motion R16G16_TYPELESS (33) holding half floats,
depth R32G8X24_TYPELESS (19)), so any other step list means the generated frames sit in
the wrong place. `REPRO_NOFILL=1` makes a texture in any format number and never fills it: what the tag accepts, no picture.

*What Intel does.* It never refuses a format: `TagFrameResource` returned 0 for every one below (also BC1, sRGB, B8G8R8A8 as motion; integer
and colour formats as depth), and its log said nothing but "Reset called" / "Required descriptor size". It reads the texture
through a typed view as float, so what a float view decodes works with the application's motion scale: typeless as float, UNORM to
[0, 1], SNORM to [-1, 1]. The integer formats are accepted too, but their integers are read as float bit patterns: wrong motion.

| Motion format (number) | Intel | Own generator now |
|---|---|---|
| R16G16_TYPELESS / FLOAT (33, 34) | generates, steps 4 px | copied as it is (the pack's layout) |
| R16G16_UNORM (35) | generates, steps 4 px | converted (was: copied as if half floats = wrong motion) |
| R16G16_SNORM (37) | generates, steps 4 px | converted (was: ignored, nothing generated) |
| R16G16B16A16_TYPELESS / FLOAT / UNORM / SNORM (9, 10, 11, 13) | generates, steps 4 px | converted |
| R32G32_TYPELESS / FLOAT, R32G32B32_TYPELESS / FLOAT, R32G32B32A32_TYPELESS / FLOAT (15, 16, 5, 6, 1, 2) | generates, steps 4 px | converted |
| R8G8_TYPELESS / UNORM / SNORM (48, 49, 51) | generates, steps 4 px | converted |
| R8G8B8A8_TYPELESS / UNORM / SNORM (27, 28, 31) | generates, steps 4 px | converted |
| R10G10B10A2_TYPELESS / UNORM (23, 24) | generates, steps 4 px | converted |
| R11G11B10_FLOAT (26) | generates, steps 4 px | converted |
| R32_FLOAT, R16_FLOAT, R8_UNORM (41, 54, 61): one channel, x only | generates (y reads 0, the probe's motion is horizontal) | refused (a vector needs two channels) |
| R16G16_UINT, R32G32_UINT, R16G16B16A16_UINT, R8G8_UINT (36, 17, 12, 50; the other UINT formats were not probed) | accepts, generated frames not moved (steps 3 / 4 / 5 px) | refused |
| R16G16_SINT, R32G32_SINT, R16G16B16A16_SINT, R8G8_SINT (38, 18, 14, 52; the other SINT formats were not probed) | accepts, garbage motion (the bar is missing from most shown frames) | refused |
| R8G8B8A8_UNORM_SRGB, B8G8R8A8, BC1 (29, 87, 71) | accepts (no picture checked) | refused |

| Depth format (number) | Intel | Own generator now |
|---|---|---|
| D32_FLOAT, R32_FLOAT, R32_TYPELESS (40, 41, 39) | generates | copied as it is |
| R32G8X24_TYPELESS, D32_FLOAT_S8X24_UINT (19, 20) | generates | plane 0 copied as it is (a region in a larger one: whole copy, read at its offset) |
| R24G8_TYPELESS, D24_UNORM_S8_UINT (44, 45) | generates | plane 0 converted (24-bit UNORM to float) |
| R16_TYPELESS, D16_UNORM, R16_UNORM (53, 55, 56) | generates | converted (16-bit UNORM to float) |
| R16_FLOAT (54) | generates | converted |
| R32_UINT, R32_SINT, R16_UINT (42, 43, 57) | accepts | refused |

The probe's picture does not depend on the depth (the bar on a flat ground has no disocclusion to fill), so for depth "generates" is
the tag and the status, not a check of the decoding; the own generator's depth conversions are checked against exact values in
`tests\convert_test.cpp` and give the same generated frames as the 32-bit float run in `tests\format_check.ps1`.

*What f5low does.* `src\xefg_formats.h` is the table (host code, tested in `tests\convert_test.cpp`), `src\xefg_convert.hlsl` the
conversion (a normalized format is decoded as a typed read would, to the pack's R16G16_FLOAT; the motion scale the application tags
multiplies it afterwards, as with Intel). A format it refuses is **logged once per format change** ("tag motion: motion vectors in
DXGI format 36 (R16G16_UINT) are not supported - no frames generated while they are tagged"; the same for a texture whose size or
region does not fit the pack), `TagFrameResource` still returns success (as Intel's does for everything), the present reports
`framesPresented` 1 and `isFrameGenEnabled` 0, and XeLL is told `SetFgEnabled(0)` until a tag it can use arrives (then on again; the
log says so). Pacing is not touched. Run `tests\format_check.ps1 -IntelLib <libxess_fg.dll>` (GPU) to check all of this: the generated frame of
every taken format is bit for bit the baseline's (motion R16G16_TYPELESS, depth R32G8X24_TYPELESS); a frame's tags decide once per frame at
Present, a refused state ends after two usable frames, and the warning is logged once per format change (`StepInputs` in `src\xefg_formats.h`).

## Exports that are not Intel's API

- `int __cdecl f5lowGetStatus(char* reason, int reasonSize)` - what the host decided for the most recent context
  (`xefgSwapChainD3D12CreateContext`). Returns `0` not decided yet (no context created) or the own generator is still being built in the background (reason
  "building its frame generator in the background": the frames pass through, `1` follows by itself), `1` a generator of ours runs (the own
  generator, or `dlssg generator (...)` in the reason), `1` also when `Generator=dlssg` could not run and `own` does (the reason then
  starts `dlssg unavailable: <why> - `),
  `2` handed over to Intel's `libxess_fg` (forwarding), `3` unavailable (own generator failed and no `libxess_fg.dll`
  to forward to). `reason` (may be null; used when `reasonSize > 0`) receives a NUL-terminated one-line UTF-8 text, cut to
  fit, for example `own generator (pack built in memory), D3D12` or
  `own generator unavailable: <what is missing> - forwarding to Intel XeFG`. Thread-safe, callable before any context;
  the state stays after the last context is destroyed.
- `double __cdecl f5lowPresentToGenerationMs()` - for the host's input latency line: the smoothed time in ms from the game's `Present` call
  to our generator starting on that frame (the later of F5Low taking it - the presenter, or with GenBlock the generation thread - and its GPU work being done, `src/host_latency.h`). `-1`
  when no frame went into generation in the last 500 ms; always with the other generators and on Vulkan. Thread-safe.
- `uint32_t xefgCudaXellCountsRenderedOnly()` - XeLL cap accounting (see `src/xefg_cuda.cpp`); 1 also while a dlssg context runs.
- `uint32_t xefgCudaDriverMultipliesReflexCap()` - OptiScaler's Reflex frame-cap fix asks at each cap decision: 1 while a
  dlssg context runs, or an own context is about to send or holds the frame generation multiplier for the driver (`DriverPacing=2` or
  `DriverFg`: from just before the first Reflex Sync; `DriverPacing=1`: from the arming of the signals to the end of their disarming)
  - the NVIDIA driver then multiplies a Reflex interval by that multiplier itself (seen in one game), so the caller gives Reflex the
  shown-frame cap undivided - else 0. A dlssg run whose OptiScaler never asked logs a warning after 600 presents.
