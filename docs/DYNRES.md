# Dynamic resolution (Demon's Souls, KytyPS5 custom build)

Branch `feature/dyn-res` (off v20261121). Off unless `KYTY_DYN_RES=1`. **Not tested in a game run.**

When the GPU keeps the frame rate below its target, **effects are lowered first, then resolution**. When there is
headroom again, resolution recovers first and effects last (Resistance 2/3 style). It needs an upscaler
(`KYTY_UPSCALER=dlss|fsr`) and a render size below the output; otherwise it logs `[dynres] off`.

## Options (environment)

| Variable | Default | Meaning |
|---|---|---|
| `KYTY_DYN_RES` | 0 | 1 on; 2 on, and a frame over budget also counts as GPU-bound |
| `KYTY_DYN_RES_FX` | 1 | 0 skips the effects stage |
| `KYTY_DYN_RES_FLOOR` | 0.75 | smallest render share of the base size (0.25-0.95) |
| `KYTY_DYN_RES_UP` | 3 | headroom windows (1.5 s each) before a step up (doubles if a step up did not hold) |
| `KYTY_DYN_RES_MAX_FPS` | 72 | highest frame-rate target (0 none); the target is also capped by refresh / frame generation |
| `KYTY_DYN_RES_FPS` | 60 | the game's own frame-rate target |
| `KYTY_DYN_RES_COARSE` | 0 | 1 lets the governor change Demon's Souls' render size (see below; untested) |

`run-windows.ps1 -DynRes` sets `KYTY_DYN_RES=1`. Logs are `[dynres] ...` lines, for example
`[dynres] effects 50% -> 25% ...` and `[dynres] render 50.0% -> 43.7% ...`.

## What changes

- **Effects stage:** `r_iblResolution` (the specular IBL / reflections buffer). In performance mode it is configured
  as HalfResX (50% of the scene's pixels) and is lowered to HalfResXAndY (25%). Where it is configured Full, the
  steps are 100 -> 50 -> 25%.
  - The game creates all four IBL targets at start-up.
  - Every reader picks the target and its UV/size factors from the live value each frame (eboot+0x9d2b90,
    0x9d66d0, 0x9d2e40, 0x9d5e90), so a step re-creates nothing.
  - The value is written once per frame from the game's own settings hook (eboot+0x90a614).
- **Scene resolution:**
  - Without `KYTY_DYN_RES_COARSE=1`, scene steps are *advisory*: they are only logged.
  - With it, a step re-runs the game's display-mode re-creation at the governor's size, at most the configured
    render size (for example 1920x1080). Each step re-creates the 3D's targets, which causes a hitch.
- **Upscalers keep their history across sizes:**
  - DLSS and FSR are created for the largest size and evaluate the rendered part.
  - On Windows, DLSS uses the Streamline subrect.
  - On Linux, DLSS uses the NGX bridge at ABI 4 (`InRenderSubrectDimensions`). `libkyty_dlss.so` must be rebuilt
    with `build-dlss-linux.sh`; an ABI 3 bridge still works, but at a fixed size.
  - Motion-vector scale follows the subrect.
- **GPU time:** timestamps around each submitted command buffer (the scheduler's TickMon thread), unioned per
  1.5 s window.

## Excluded effect buffers (and why)

These are fixed fractions of the scene targets, set at creation. The game has no live resolution control for them,
so lowering them would need re-creation plus reverse engineering of every consumer's constants (under 75%
confidence). The emulator cannot rescale them transparently either, because the guest compute shaders address
texels by integer coordinates.

Excluded:
- fog / volumetrics (FogRaymarch, Scatter, Cull, MediaArray);
- particles (ParticleColor_HalfRes / UltraLowRes, ParticleDistortion);
- bloom / post (PostColorHalfRes_A/B, FullscreenBlur);
- SSAO;
- SSR (and its tile history);
- DOF (and AlphaDofAmount_HalfRes);
- motion blur;
- AmbientDominantDirection_HalfRes;
- MainDepth_HalfRes.

With `KYTY_DYN_RES_COARSE=1` they follow the scene size anyway, because they are derived from it.

## Tests

`dyn_res_governor_tests` (`tests/DynResGovernorTests.cpp`) covers:
- effects lowered first and the scene second;
- the scene recovering first and effects last;
- the separate effect headroom estimate;
- the floor, the DLSS range and the 33% share;
- `KYTY_DYN_RES_FX=0`;
- up-step backoff.

## Risks

- None of this has been run in the game.
- **IBL switch:**
  - It may show one frame of stale reflection history.
  - Render threads may read the value mid-frame, because the write happens on the game thread at its settings
    hook.
  - The win is small: only the specular IBL buffer.
- **Coarse mode:** a hitch on each step, and its mid-game safety is unverified.
- **Pattern-matched:** only build 01.007.000 is pattern-matched. Other builds log that the hook was not found and
  change nothing.
- **Maintenance:** a custom build; it must be re-merged onto each upstream release.
