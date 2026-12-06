# Demon's Souls graphics controls and Cinematic timing

These controls are on the **Graphics** page of the Windows launcher. Set each control independently. Geometry, shadow distance, and filtering can be combined with the game's **Cinematic** visual mode.

## Effects and antialiasing

| Control | Effect | Command-line option |
| --- | --- | --- |
| Disable Bloom | Turns off the bloom pass. | `-NoBloom` |
| Disable Vignette | Forces the edge-darkening strength to zero. | `-NoVignette` |
| Disable Film Grain | Turns off grain and sets its strength to zero. | `-NoFilmGrain` |
| Disable Motion Blur | Turns off motion blur and sets its strength to zero. | `-NoMotionBlur` |
| Disable Depth of Field | Turns off near and far defocus. | `-NoDepthOfField` |
| Lens Distortion | Allows the game's full-screen wave distortion when On. The default is Off. Particle distortion uses its own pass. | `-LensDistortion` |
| Chromatic Aberration | Adds RGB separation at the edges in the emulator's presenter when On. The default is Off. | `-ChromaticAberration` |
| Upscaler > Off | Disables the game's temporal AA, camera jitter, and its static, motion, and history sharpening. | `-Antialiasing off` |

The five **Disable** switches are opt-in. The game can still dispatch its antialiasing shader with **Upscaler > Off** because the shader also writes the spatial output. In GPU captures of the same dispatch, the temporal branch bit changed from 1 to 0 and the static, motion, and history sharpening strengths changed from 2.5, 2.5, and 0.8 to zero.

**Sharpening** with DLSS or FSR controls RCAS on that upscaler's output. **Off** sets its strength to zero. The game and the emulator upscalers each have their own sharpening paths.

The guest-side overrides use the executable layout and named console variables observed on PPSA01341 01.007.000. Before applying a change, KytyPS5 checks the executable's writable segment, the variable name, and the variable's pointer to the expected render setting. It writes to the console value and the renderer's backing storage so that an in-game reset is reapplied at the next flip. Builds with a different layout or variable identity skip the affected overrides.

## Geometry, shadows, and texture filtering

**Geometry Detail** changes three tessellation controls. Higher density and smaller edge lengths can retain more detail on meshes that use tessellation. The fade-out distance controls how far from the camera the extra detail remains visible.

| Geometry Detail | Density | Fade-out start | Smallest edge length | CLI |
| --- | ---: | ---: | ---: | --- |
| Visual Mode | Game value | Game value | Game value | `-GeometryDetail 0` |
| Low | 5 | 9 | 0.05 | `-GeometryDetail 1` |
| Standard | 8 | 12 | 0.04 | `-GeometryDetail 2` |
| High | 13 | 13 | 0.04 | `-GeometryDetail 3` |
| Very High | 18 | 15 | 0.02 | `-GeometryDetail 4` |
| Ultra | 24 | 18 | 0.015 | `-GeometryDetail 5` |

On the tested 1.07 build, the stock Cinematic values were 18, 15, and 0.02. **Ultra** is the highest detail setting in this list. The difference varies by mesh and distance.

**Shadow Distance** sets an upper bound on the sun-shadow distance. **Full** uses the game's own distance. **60 m**, **40 m**, and **25 m** shorten the maximum reach and preserve a scene's shorter distance. Use `-ShadowDistance 0`, `60`, `40`, or `25`.

**Texture Filtering** offers **As Original**, **8× Anisotropic**, and **16× Anisotropic**. Higher anisotropy can retain texture detail on surfaces seen at a steep angle, such as floors viewed into the distance. Eligible linear, mipmapped material samplers use at least the chosen level. Use `-TextureFiltering 0`, `8`, or `16`.

The manual controls were inspired by [Monumental](https://github.com/v-maxson/Monumental).

## Windows fullscreen HDR

With **HDR** and **Fullscreen** enabled on an HDR10-capable display, the Vulkan presenter selects HDR10 PQ from startup and keeps it active when the game sends an SDR logo or loading frame. It converts the SDR frame using Windows' SDR reference white for that display. Guest PQ frames continue through the ordinary HDR presentation and highlight mapping. The presenter returns to per-frame color-space selection if SDR conversion fails. [Windows SDR white level](https://learn.microsoft.com/en-us/windows/win32/api/wingdi/ns-wingdi-displayconfig_sdr_white_level)

The Windows presentation limiter reads the active display mode periodically and refreshes that reading after a swapchain recreation. The log reports the monitor refresh and guest vblank separately. The tests covered a 165 Hz TV and a 144 Hz ultrawide, with a 120 Hz guest clock on both. [Windows display modes](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-enumdisplaysettingsw)

## Cinematic at 60 FPS with 2× frame generation

1. Choose **Cinematic** in the game's Display settings.
2. Enable the launcher's **120 FPS** option and choose **2× DLSS Frame Generation**. The 120 FPS option selects a 120 Hz guest clock. Cinematic requests one frame every two guest vblanks, so the base is 60 FPS. A 60 Hz guest clock produces a 30 FPS base with the same interval.
3. Point the launcher to the NVIDIA Streamline runtime. For the tested setup, select **Preset B** for **Frame Generation** in the NVIDIA driver's profile for KytyPS5. The tested versions were [Streamline 2.14.16](https://github.com/NVIDIA-RTX/Streamline/releases/tag/v2.14.16) and [DLSS 310.9.16](https://github.com/NVIDIA/DLSS/releases/tag/v310.9.16).
4. Enable HDR, fullscreen, and VSync to reproduce the 4K HDR test.

The tested profile set the NVIDIA NVAPI Frame Generation preset selector (0x10E41DF1) to B (2) and enabled the Frame Generation override (0x10E41E03). Apply these to the KytyPS5 application profile. [NVIDIA driver setting definitions](https://github.com/NVIDIA/nvapi/blob/main/NvApiDriverSettings.h)

This command sets the timing and display options.

```powershell
.\run.cmd -Fullscreen -Hdr -PresentMode Fifo -Fps120 -FrameGen 1 -StreamlineDir "C:\path\to\Streamline"
```

`-FrameGen 1` adds one generated frame to each rendered frame. In the 4K HDR Outpost Passage test, the game averaged **59.58 rendered FPS** over 12 seconds and Streamline reported two frames presented per render. The NVIDIA runtime confirmed Preset B active during gameplay with its signed FG DLL 310.9.16.0.

A local experiment allowed a gameplay flip on each vblank and measured about 80 rendered FPS in the Outpost Passage. Manual play revealed accelerated character motion. Cinematic keeps the game's original two-vblank interval. Generated frames increase the presentation rate while the game continues clocking its own frames at 60 FPS.

## Shader cache after an update

The saved shader-translation cache keys include the executable's size and modification time. A new emulator binary can trigger a one-time regeneration of those translations. The existing static pipeline binaries can still load. After a cold run regenerated 17,696 programs in 42 seconds on the test PC, a second launch reused all 17,696. Let background shader preparation finish and close the game normally to retain the warmed cache.

## Validation on version 01.007.000

The original tests used Demon's Souls PPSA01341 01.007.000 on Windows 11 with an i9-13900K and RTX 5090. Gameplay tests used copies of saves.

- Checked the effect flags and render values in the Nexus. When test writes restored the vignette, grain, blur, or depth-of-field strengths, the overrides set them back to zero.
- Compared the temporal branch and sharpening values in stock and AA-off GPU dispatch captures. Checked the two optics switches independently in the launcher and validated both Vulkan presentation shaders.
- Confirmed Ultra's geometry values and the shadow cap in the renderer. A scene value of 120 was reduced to 60, while a value of 20 held. Vulkan sampler logs confirmed both 8× and 16× material filtering.
- Verified HDR10 PQ at fullscreen startup, in Cinematic gameplay, and after switching to windowed mode and back. The Windows and NVIDIA driver reads confirmed 10-bit HDR output.
- Confirmed the 60 FPS base, 2× output, and active Preset B during the Outpost Passage test. Streamline reported one presented frame during the opening logo sequence and two during supported 3D gameplay.

The pull-request implementation was also rebuilt from a clean checkout. It passed Windows Release builds of the emulator, shader precompiler, and launcher, and Vulkan 1.3 SPIR-V validation for both presentation shaders. The launcher dry run verified the effect switches, the three manual detail fields, AA Off and the independent optics toggles.

On the 5120×1440, 144 Hz HDR display, the pull-request build averaged 60.25 rendered FPS in a 12-second Cinematic Nexus run. The run logged Ultra geometry, the 60 m sun-shadow cap, a 16× material sampler and all five effect overrides. HDR10 PQ was active at startup and through a windowed and fullscreen round trip.

A second ultrawide pass enabled Preset B. The PR build averaged 60.33 rendered FPS and the installed build averaged 59.83 in the same Nexus scene. The driver reported one presented frame per render for both builds on that display. The earlier 4K HDR TV run is the verification for two presented frames per render.
