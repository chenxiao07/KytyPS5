// Dynamic resolution (KYTY_DYN_RES, off by default): a governor that steps the 3D's render size down when the GPU
// holds the frame rate under its target and back up when it has room, as Alex's Resistance ports do theirs
// (ps3recomp libs/video/rsx_fsr.inc dynres_tick). It acts only with an upscaler (DLSS, FSR) and a render size below
// the output, and only through a game-side control that applies its size (Demon's Souls: KYTY_DYN_RES_COARSE,
// loader/demonsSoulsDynRes.h); without one it only says what it would do. The upscalers are made for the largest size
// and keep their history across the steps (frame-gen.h UpscaleInputs::capacity).
//
// Effects first (KYTY_DYN_RES_FX, on with KYTY_DYN_RES; 0 off): where a game-side control can lower its effects'
// resolution without re-creating anything (Demon's Souls: its specular IBL / reflections buffer, r_iblResolution,
// loader/demonsSoulsDynRes.h), those stages come before the scene's steps and recover after them, as in Resistance 3.
//
// KYTY_DYN_RES=1 on (2: a frame over the budget counts as GPU-bound too), KYTY_DYN_RES_FLOOR=0.25-0.95 the smallest
// share of the base size (0.75), KYTY_DYN_RES_UP=1-32 headroom windows before a step up (3), KYTY_DYN_RES_MAX_FPS the
// highest target (72; 0 none), KYTY_DYN_RES_FPS the game's own target (60). The GPU's time comes from timestamps around
// the command buffers the scheduler submits (live-trace.h, taken while this is on). Logs "[dynres]" lines.
#ifndef EMULATOR_SRC_LOCAL_DYN_RES_H_
#define EMULATOR_SRC_LOCAL_DYN_RES_H_

#include "dyn-res-governor.h"

#include <cstdint>

namespace Libs::Graphics::DynRes {

// KYTY_DYN_RES: 0 off, 1 on, 2 on with frames over the budget counted as GPU-bound.
[[nodiscard]] int Mode();
[[nodiscard]] inline bool Wanted() {
	return Mode() != 0;
}
// A game-side control applies Target() from now on: `base` its largest size (the render targets' size, never
// exceeded).
void SetController(Size base);
[[nodiscard]] bool Controlled();
// The size the governor asks for (the base until it steps), and the smallest it will ask for (0x0: none yet).
[[nodiscard]] Size Base();
[[nodiscard]] Size Target();
[[nodiscard]] Size Least();
// DLSS's smallest input in the mode it took: no step below it.
void NoteUpscalerRange(uint32_t least_width, uint32_t least_height);
// KYTY_DYN_RES_FX: effect stages wanted (KYTY_DYN_RES on, KYTY_DYN_RES_FX not 0).
[[nodiscard]] bool EffectsWanted();
// A game-side control's effect stages: `percents[i]` the effects' resolution at stage i as a share of the scene's (for
// the logs; [0] as configured), `count` at most 4. Count 1: none.
void SetEffects(const uint32_t* percents, uint32_t count);
// The effect stage the governor asks for (0: as configured).
[[nodiscard]] uint32_t EffectStage();
// The display's refresh rate (Hz; 0 unknown).
void NoteRefresh(int hz);
// Kyty.TickMon thread: a submitted command buffer ran on the GPU from `begin_ns` to `end_ns`.
void AddGpuSpan(uint64_t begin_ns, uint64_t end_ns);
// Render thread, once per frame with the 3D (the super resolution dispatch): the size it was rendered at, the output's,
// and whether an upscaler (not the stretch) makes the output. `presented`: frames shown per rendered frame (frame
// generation).
void OnFrame(Size render, Size output, bool upscaler, uint32_t presented);

} // namespace Libs::Graphics::DynRes

#endif // EMULATOR_SRC_LOCAL_DYN_RES_H_
