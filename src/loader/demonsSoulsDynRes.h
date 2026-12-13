#pragma once

// KYTY_DYN_RES_COARSE=1 with KYTY_DYN_RES=1 (off by default; untested in a run): dynamic resolution's control for
// Demon's Souls' PS5 Pro path (KYTY_UPSCALER, display mode 5, with KYTY_RENDER_HEIGHT making its size): the governor's
// size (local/dyn-res.h) is applied through the game's own display-mode change. The video settings' setter (01.007.000
// eboot+0x90a600) runs every frame with the mode the settings hold and re-creates the 3D's render targets only when the
// mode changes; a thunk makes it re-create them for the same mode 5 when the governor's size differs from the one
// applied, after writing that size where DemonsSoulsRenderSize::Install wrote the render size (the mode 5 case's pair
// and the size query's tables). Everything the game derives from its targets' sizes follows, as on a change in the
// options menu; each step costs a re-creation of the targets (a hitch) and the upscaler keeps its history (made for the
// largest size, frame-gen.h UpscaleInputs::capacity). Sizes stay at most Install's (FitsRenderTargets holds) and at
// least DemonsSoulsRenderSize::LeastRenderHeight.
// Effects first (KYTY_DYN_RES=1, KYTY_DYN_RES_FX not 0; without KYTY_DYN_RES_COARSE too): the same per-frame hook
// writes the governor's effect stage into r_iblResolution (the render settings' +0x76c, 01.007.000's pointer at
// eboot+0x26d22f0): the configured value (the performance mode's HalfResX), then HalfResXAndY (Full first where
// configured). All of its targets are made at start-up and every reader picks the target and its UV factors from the
// value each frame (eboot+0x9d2b90, 0x9d66d0, 0x9d2e40, 0x9d5e90), so a stage re-creates nothing.
namespace Loader {
struct Program;
namespace DemonsSoulsDynRes {
void Install(Program* program);
} // namespace DemonsSoulsDynRes
} // namespace Loader
