// The small decisions of UI composition that need no GPU, so a host test can check them (tests/pack_ui_test.cpp part 5).
#pragma once

namespace xefgown
{

// The UI texture's format against the swap chain's (ColourFamily: 1 R8G8B8A8, 2 B8G8R8A8, 3 R10G10B10A2). The pack's UI slot is
// 8-bit RGBA: on an 8-bit swap chain the texture must be of the swap chain's own family (the red / blue turn follows it); on the HDR10
// one (3) an R10G10B10A2 or B8G8R8A8 texture would be read as RGBA8 (noise / red and blue swapped), so only R8G8B8A8 goes.
inline bool UiTextureFamilyOk(int fam, int scFam)
{
    return fam != 0 && (scFam == 3 ? fam == 1 : fam == scFam);
}

// AUTO's choice of the output layer's mode (hud / ui: what was tagged this frame). The kernel (tools/kernels/gen_blend_ptx.py) blends
// the 8-bit UI over the colour as it is, no transfer curve: on an HDR10 swap chain (PQ) that puts white UI at PQ 1.0 (about 10000 nits).
// So AUTO does not pick the modes that blend the UI texture (2, 3, 5) there; mode 4 (the HUD-less colour and the back buffer, both PQ)
// and mode 1 stay.
inline unsigned AutoUiMode(bool hud, bool ui, bool hdr10)
{
    if (hdr10)
        return hud ? 4u : 1u;
    return hud && ui ? 3u : hud ? 4u : ui ? 2u : 1u;
}

// The frames API (include/f5low_frames.h): HUD-less colour is only used when the host asked for UI composition (CreateInfo flag) and the
// pack can do it; otherwise mode 1, as before the pack had UI inputs (anything the host applied after the HUD-less capture would put
// the whole picture in the mask).
inline unsigned FramesUiMode(bool hudless, bool packHasUi, bool hostOptedIn)
{
    return hudless && packHasUi && hostOptedIn ? 4u : 1u;
}

} // namespace xefgown
