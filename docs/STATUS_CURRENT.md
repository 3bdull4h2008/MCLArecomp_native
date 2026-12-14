# MCLA PC — Current Status

Current defaults and dated verification evidence for the Xbox 360 to PC static recompilation of
Midnight Club Los Angeles. Setup and the first build live in [README](../README.md). Benchmark numbers
and dated entries are historical measurements, not current defaults.

Navigation: [Build & run](#build--run-commands) · [Active defaults](#active-defaults-buildcachemclatoml) ·
[P0–P4](#p0p4-status) · [Open issues](#known-open-issues) · [Switches](SWITCHES.md) ·
[Root-cause ledger](ROOT_CAUSE_VALIDATION.md)

## Build & Run Commands
- **Setup**: see `README.md` (toolchain, content, first build).
- **Build**: `cmd /c build_on_e.bat build` -> produces `build/mcla.exe`
- **Run prerequisite (2026-12-03)**: the dev output `build/` has no `dxcompiler.dll`/`dxil.dll`; a dev run resolves them only from the untracked `.research` tree. Put the pair beside `mcla.exe` or pass `MCLA_DXC_DIR=<dir>` when running the exe outside the repo; without it the engine latches DXC unavailable and refuses every new PSO key (warm cached draws still work). The launcher install already downloads the pinned pair beside `mcla.exe`, so only dev builds need this. Check any layout first: `python tools/dxc_layout_check.py --exe <exe> --cwd <dir>`. Evidence: `build/deepseek_remaining/vinyl_pso/REPORT_REFUSAL.md` §1, §5.
- **One-command verify**: `python tools/verify.py --soak-sec 20` (or `--skip-build`)
- **Log summary**: `python tools/log_summary.py build/cache/mcla.log`
- **Unit tests**: `python tools/test_ppc_disasm.py`, `python tools/test_p0_census.py`, `ninja -C build check_p0_audit check_xmem_lzx`
- **Launcher**: `../mcla-launcher/out/mcla_launcher.exe` (sibling repo; build via `build.bat`, test via `--selftest`)

## Active Defaults (`build/cache/mcla.toml`)
Current defaults for the working tree.
- `renderer_mode = native`, `resolution_scale = 2` (or `1` for 720p), `mcla_fps = 60`, `vsync = true`
- `mcla_aspect_ratio = auto`, `mcla_display_gamma = tv`, `mcla_settings_menu = 1`
- `mcla_motion_blur = 0`, `mcla_race_shadows = 1`, `mcla_fast_car_shadows = 0`
- Keybinds: WASD (`W`/`S`/`A`/`D`) + RT/LT synced in launcher (`W`/`S`)

## P0–P4 Status
Current verdicts; a leading date records when that verdict was last taken.
- **2026-11-30:** readiness verdicts, the immediate-vertex lifetime root cause/fix, the FPS plan and the agent operating rules live in `docs/evidence/READINESS_P0_P4.md` (supersedes the P0 row below where they differ).
- **P0 (Core 3D & Stability)**: **Open** — native color resolve transitions and the host vblank flip status are fixed. The reproduced opening-street blackout has a vertex-stride correction. A longer driving run found additional blackout frames; F-1000 verifies that the world resolve covers the full frame, that boot-time queue evictions are not the cause, and that a captured black frame fails in the composite pass while the HDR world is populated. The blackout is intermittent across identical runs (0/64 to 19/61 samples), so a deterministic repro is still required. F-1001 reproduces the separately observed resource relocation failure (poison fixup pointer, null descriptor table) and bounds its 452k-iteration soft-park retry storm; the producer of the poison descriptor remains open. See the first-push regression check below.
- **P1 (Ultrawide & High-FPS)**: **Partial** — aspect presets and custom window sizes pass startup checks. A gameplay matrix for camera, HUD, frame pacing, and fullscreen remains open. `MCLA_HUD_SCALE` accepts `0.5..1.5`; `MCLA_NO_CAM_SMOOTH=1` disables `SmoothedCamDt`.
- **P2 (GPU Timing, Caps, HDR10)**: **PASS** — `P2-CAPABILITIES`, `P2-GPU-TIME` timestamp queries, opt-in HDR10 (`MCLA_HDR=1` -> `R10G10B10A2_UNORM` + ST.2084 PQ).
- **P3 (Audio)**: **PASS** — `sub_823EDE38` XMA poll capped from 125ms to 2ms (`MCLA_XMA_POLL_US` / `MCLA_XMA_POLL_BLOCK=1`).
- **P4 (Mod Loader & Universal Modding Engine v1)**: **PASS** — `mods/` loose-file & `.rpf` override layer in `RpfVirtualFileSystem` (`MCLA_NO_MODS=1` off-switch). Universal texture override engine (`ModTextureManager`, native BMP + WIC PNG decoders, `build/cache/texture_dump/`, contentHash/guestAddr lookup) verified.

## Verified Benchmark Runs (2026-11-26 & 2026-11-27 Verification Battery)
Historical measurements. Each entry names its log, duration and `--scale`; GPU/CPU numbers are not comparable
across entries with different flags, capture load or render scale.
- **Shader NaN/Inf Sanitization, Split-Tile & Allocator Pool Milestone (`resolve_opt_55s_5.log`, 55s, `--scale 1`, active 3D driving)**: `BOOT_RC=124 survived=1`, `GATE PASS` (0 fatal errors, 0 asserts, 0 c0000005, 0 zombies).
  - **Visual Defect Elimination**: Verified fix for full-scene 3D blackouts and horizontal black bands (`media_1795770758346_224d2ec2.png` & `media_1795770765145_e0fa3932.jpg`). Telemetry caught **92 guest vertex stream NaN instances** (`VERTEX-UV off24=FFFFFFFF(-nan)`) successfully intercepted by PS NaN/Inf guards and safe math helpers (`xrcpf`, `xrsqf`, `xlogf`, `xexpf`, `xsqrtf`).
  - **Predicated Split-Tile Invariant**: Verified `!isSplitTile` and `!isSplitDepthTile` guards on `canSkipColorCopy` / `canSkipDepthCopy` prevent skipped horizontal/vertical slice resolves.
  - **GPU & Allocator Telemetry**: Stall-free secondary command allocator pool operating with 0 fence deadlocks. GPU frame time steady at **`1.56 – 2.42 ms`** (`passAvg[shadow=0.07, main3d=0.73-0.89, postfx=0.53, resolve=0.38-0.39, scanout=0.04]`). Frametime `p50=33.9–37.5ms` during 181 first-pass PSO compilations.
- **Stage2 CPU Cross-Frame Staging Reuse & IA Caching Milestone (`resolve_opt_55s_4.log`, 55s, `--scale 1`, active 3D driving)**: `BOOT_RC=124 survived=1`, `GATE PASS` (0 fatal errors, 0 asserts, 0 c0000005, 0 zombies).
  - **Framerate Milestone**: Reached continuous active 3D driving of **`40.0 – 43.3 FPS`** (all-time peak **`43.3 FPS`**, up from 38.6–40.7 FPS).
  - **Frametime Percentiles**: `p50` frametime dropped to **`22.7 – 23.8 ms`** (from 24.5–25.8 ms), `p90` dropped to **`24.9 – 25.6 ms`** (from 26.4–29.1 ms), `max=26.6–30.7 ms`, jitter **`gt33=0..1`**, **`gt100=0`**.
  - **Stage2 CPU Telemetry**: `tb[memoHit]` increased to **`98,438 – 99,343`** (+5k extra hits/2s) via cross-frame persistent staging SRV reuse; `viewport+ia` CPU time dropped to **`22.7 – 23.6 ms`** via IA state redundancy caching; `drawcall` CPU time reduced to **`1026 – 1030 ms`**.
  - **GPU Gap-Free Time**: Steady at **`1.49 – 1.52 ms`** (`main3d=0.54ms, postfx=0.54ms, resolve=0.42ms, scanout=0.02ms`).
- **GPU Resolve Gap-Free Timing & DXT Dumper Milestone (`resolve_opt_55s_2.log`, 55s, `--scale 1`, active 3D driving)**: `BOOT_RC=124 survived=1`, `GATE PASS` (0 fatal errors, 0 asserts, 0 c0000005, 0 zombies).
  - **Resolve Timing Fix**: Fixed mid-frame command list flush gap measurement in `FlushActiveCommandLists()` and persistent descriptor heaps in `MirrorDepthResolvePass`. `resolve` pass GPU time plummeted from **`22.45 – 27.68 ms`** down to **`0.42 – 0.43 ms`** (**98% reduction**), revealing the TRUE gap-free GPU frame time of **`1.44 – 1.57 ms`** on RTX 3070 Ti!
  - **Gap-Free 5-Bucket `P2-GPU-TIME`**: `gpuMs=1.39-1.46ms` (avg: **`1.57 - 1.72 ms`**, min: `1.38 ms`, max: `2.40 ms`). Pass breakdown: `shadow=0.00ms, main3d=0.60-0.75ms, postfx=0.52-0.53ms, resolve=0.42-0.43ms, scanout=0.02ms`.
  - **Framerate & Pacing**: Maintained **`38.6 – 40.7 FPS`** continuous driving with tight jitter: `p50=24.5-25.8ms`, `p90=26.4-29.1ms`, `gt33=0..2`, `gt100=0`.
  - **DXT1/DXT3/DXT5 Texture Extraction**: Zero-dependency CPU BC1/BC2/BC3 decoders verified in `dxt_dump_3d_25s.log`; total extracted textures in `build/cache/texture_dump/` expanded from `1,112` to **`1,216` unique textures** (+104 new decoded textures).
- **Universal Modding Engine v1 Milestone (`mod_tex_dump_30s.log`, 30s, `--scale 1`, `MCLA_DUMP_TEXTURES=1`)**: `BOOT_RC=124 survived=1`, `GATE PASS` (0 fatal errors, 0 asserts, 0 c0000005).
  - **Telemetry**: `MODS: loaded 1 mod(s), 26 file override(s): [keyboard_prompts]`, `MOD-TEX: indexed 1 texture override(s) from 1 mod(s)`.
  - **Texture Dumper (`MCLA_DUMP_TEXTURES=1`)**: Successfully dumped **1,112 unique textures** into `build/cache/texture_dump/` on-the-fly without crashing or corrupting frame flow.
  - **Atlas Candidates Identified**: Filtered 260 UI/Atlas BMPs and pinpointed 8 primary button/controller atlas candidates (`6065bb94ad4c8099` 256x256, `70b6f7aee1350b27` 256x256, `1a592fc21521fd3d` 512x512, `2369fa23bfe0d075` 1024x512) for keyboard prompt atlas injection via `gen_keyboard_prompts.py`.
- **Optimization Wave Milestone (`opt_wave_55s.log`, 55s, `--scale 1`, active 3D driving)**: `BOOT_RC=124 survived=1`, `GATE PASS` (0 fatal errors, 0 asserts, 0 c0000005).
  - **`a-barrier` Elimination**: `TwoStageRing` `RESOLVE_GUEST` non-barrier allowlist dropped `a-barrier` stalls from `969 ms / 2s` down to **`30 ms / 2s`** (**97% reduction**, reclaiming over 900ms of CPU frame time!).
  - **Framerate & Pacing**: Increased from `34.1–36.3 FPS` up to **`39.6 – 41.6 FPS`** under active 3D city driving; `p50` frametime dropped to **23.8 ms**, `p90=26.2 ms`, `gt100=0`, `gt33=0..1`.
  - **`missWhy[3]` Resolution**: Dropped from `16,269 / 2s` down to **`2,095 / 2s`** (**87% reduction**) via per-slot `TexBindMemoSlot` `resolvedKey` and `lastWriteOrder` tracking.
  - **5-Bucket GPU Timing (`kTsSlotsPerFrame=512`)**: True unsaturated GPU times: `shadow=0.00ms, main3d=0.48-0.54ms, postfx=0.54-0.68ms, resolve=20.45-22.21ms, scanout=0.02-0.03ms`. Total GPU: `18.86 – 23.50 ms`.
- **System v2 Milestone (`system_v2_2k_20s.log`, 20s, `--scale 2`)**: `BOOT_RC=124 survived=1`, `GATE PASS` (0 fatal errors, 0 asserts, 0 c0000005).
  - **Unified Settings Contract**: Validated `python tools/gen_settings_contract.py --check` -> **IN SYNC** across Launcher (`generated_settings_contract.h`) and Engine (`generated_settings_manifest.h`). 43 menu save names, 35 env vars, 29 child env vars, 14 CVar mappings in strict lockstep.
  - **Atomic Launcher & MODS Manager**: `mcla-launcher` writes settings atomically via `.tmp` + `MOVEFILE_REPLACE_EXISTING`, with native MCLA-styled MODS Manager (`modlist.txt`). `out/mcla_launcher.exe --selftest` -> **SELFTEST_PASSED**.
  - **Telemetry (`CACHE-HEALTH`)**: `texBind=98.91% - 99.64%`, `tex[entries=33 resMB=4 evict=0]`, `srvWraps=0`, `psoHits=485,457`, `psoCompiles=0`, `resolved=3`.
  - **5-Bucket GPU Timing (`P2-GPU-TIME`)**: Total GPU frame ms: **0.13 – 0.15 ms** (`passAvg[shadow=0.00 main3d=0.00 postfx=0.07-0.08 resolve=0.05 scanout=0.02]`).
- **Static & Cache Wave 2K Soak (`static_wave_2k_25s.log`, 25s, `--scale 2`)**: `BOOT_RC=124 survived=1`, `GATE PASS` (0 fatal errors, 0 c0000005, 0 asserts).
- **5-Bucket GPU Timing (`P2-GPU-TIME`)**:
  - Total GPU time: **0.14 – 0.16 ms** (`gpuMs=0.14 avgMs=0.14 minMs=0.13 maxMs=0.17`).
  - Pass breakdown: `passAvg[shadow=0.00 main3d=0.00 postfx=0.07-0.09 resolve=0.05-0.06 scanout=0.02]`.
- **Framerate & Frame Pacing (`perf_audit_8s.log`, `--scale 2`, `MCLA_PERF_FRAMES=1`)**:
  - `frames=113..114`, **fps=56.4 – 56.7 FPS** (vsync capped to 60 Hz).
  - Frametime percentiles: **p50=17.7 – 17.8 ms**, **p90=20.3 – 20.4 ms**, **p99=20.9 – 21.5 ms**, **max=21.1 ms**.
  - Jitter gates: **gt33=0**, **gt100=0** (zero frames exceeding 33ms during steady-state).
- **Static Texture & PSO Cache Health (`MCLA_PERF_STAGES=1`)**:
  - `m_texBindSet` 512-slot cache: `memoHit=142,678 – 185,250` per 2s window (hit rate **99.76%**).
  - `missWhy[3]` (stale `rtPassEpoch` on static textures) reduced from 13,000/2s down to **0**.
  - `missWhy[2]` (`srvTableEpoch` eviction thrashing) = **0**.
  - `psoWorker[compiles=0 totMs=0]`, `vsXlMiss=0`, `psXlMiss=0` (zero runtime compilation stutter).
  - `DXIL-CACHE`: anchored to `PsoExecutableDirectory() / "dxil_cache"` with confirmed hits from `build\dxil_cache\`.
- **Visual Defect & Regression Resolutions**:
  - Car ground shadow pitch-black quad: resolved (`fb.BlendOp == MIN` evaluates `lerp(1.0, rgb, alpha)` unshadowed identity 1.0).
  - `F:385` vertical black cut (`x=50%`): resolved (`isHalfTileMismatch` preserves exact EDRAM base matches).
  - Arbitrary horizontal black bands & 3D blackouts: resolved (`s_cbBankTable` / `s_psBankTable` keyed on monotonic 64-bit `m_beginFrameBegins` instead of 3-deep ring index).
  - Window close hang & console hide: resolved (`app.Shutdown(); std::exit(0);` and `ShowWindow(c, SW_HIDE)` unless `MCLA_DEBUG_CONSOLE=1`).
- **Process Hygiene**: Clean exit on soak expiration, **0 zombie `mcla.exe` processes**.

## Known Open Issues

**Performance priority:** stabilize frame pacing during asset streaming before
raising average FPS. The acceptance route must exercise sustained city driving
and map zoom in and out. Compare frame-time p95 and p99, the longest hitches,
and hitch counts under matched settings. This is a tracked goal for a separate pass.

1. **In-game `OPTIONS`**: Pause → SETTINGS → OPTIONS now includes DISPLAY and PERFORMANCE below the four original rows. Both screens use the same settings contract as the PC rows on the SETTINGS tab. See `docs/evidence/PC_SETTINGS.md` §9.
2. **`MCLA_CMDBUF_CACHE=1`**: Protected with dynamic transform checks; default enabled.
3. **Working Tree**: Uncommitted performance and visual fixes ready for staging.

## 2026-11-28 — verified graphics session (F-998, F-999)

- **Default-on changes:** CP/MMIO/EDRAM hardware emulation removed with per-path `MCLA_KEEP_*` rollbacks; `m_resolved` now aliases host RTs (`DIRECT-RESOLVE`); `isSplitTile` covers X as well as Y; texture-cache budgets are launcher-adjustable (`mcla_texture_cache_soft_mb/hard_mb`, defaults 3072/3584 MB).
- **Evidence:** `build/emu_base_60s.log` vs `build/emu_off_60s.log` (both GATE PASS, no fatal/assert; CP-DRAW 13,304 -> 0, CP-T0-CAP 3,380 -> 0, native draws 617 -> 676, resolve refusals 4 -> 3). `build/drive_base2_85s.log` GATE PASS with `DIRECT-RESOLVE`=251 and native draws intact. Sheet `build/drive_base2/sheet.png` visually intact (garage/car select).
- **Identical-texture re-import pulse fixed:** 11 repeats -> 1 for base 149B1000 with gaps 2.91/2.88/1.70/1.58/1.55/1.50 s (`build/cidpulse_40s.log`), after deriving contentId from linearized payload hash (`build/cidfixed_40s.log`).
- **Do not use globally:** `MCLA_TEMP_FORCE_CULL_NONE=1` blanks the 3D world (`build/drive_cullnone/sheet.png`) and raises resolve refusals 4 -> 24.
- **Open visual verification:** no A/B sheet reached street traffic; car-light black rectangles and half-screen blackout remain unverified visually. The MIN-blend black-rectangle mechanism is already fixed per `RENDER_NOTES.md`.

## First-push regression check

- The local `origin/master` reflog first recorded a push at `06e301b`. The rewritten public branch starts at `4b06821`. Their `src/` difference is confined to diagnostic changes in two D3D12 backend files. The original commit lacks the `generated/ppc_xenon` translation units required by its CMake configuration. The historical executable available locally is a reconstruction of `4b06821` using local generated files. Both renderer source blobs match that commit. Four sampled generated files match the current workspace.
- Native color resolve keeps an independent D3D12 destination texture. A resolve is a snapshot with its own extent and state. Aliasing the live source skipped copy-in transitions but still emitted copy-out transitions for both handles to the same resource. The debug-layer A/B (`build/native_resolve_before_32s.log`, `build/native_resolve_after_32s.log`) measured 63 → 0 occurrences of D3D12 message 527. Both runs passed the fatal-error gate.
- In the 45 s pair with the debug layer off (`build/native_resolve_speed_{before,after}_45s.log`), the last six frame windows were 23.9–51.2 FPS before and 36.3–41.7 FPS after. Recent resolved GPU pass samples rose from ~0.03 to ~0.43 ms with the copy restored. These scripted runs measure frame pacing on this machine. A matched street route is still needed to compare sustained FPS and check night lights, maps, post-processing, and texture stability.
- Launcher readiness now survives changing `cache/mcla.toml` and the mod list. The standalone launcher self-test covers fresh folder creation, settings writes, mod list writes, and rejecting an altered executable. Pause `DISPLAY` exposes the same aspect presets as the launcher. The launcher accepts custom window sizes in the engine's existing range of 640–7680 by 480–4320, with an independent internal render scale. Windowed 15 s smoke tests passed at 1024×768, 1680×720 and 2560×720 with aspect ratios 4:3, 21:9 and 32:9 respectively (`build/native_aspect_*_15s.log`).
- A separate 48 s profiling run hit a guest relocation failure at `build/native_p0_stages_48s.log:1114` (reason string at guest VA `0x82009840`: `Invalid fixup, address is neither virtual nor physical`). The repeated dispatcher messages share this signature. The same 48 s invocation with the previous executable passed. The failure remains open because the two earlier paired runs passed and the warning-level relocation diagnostics were suppressed in this capture.
- A fixed-seed `0x2` 47 s comparison used the same runtime options and an automated input schedule. The reconstructed public root (`build/first_public_root_47s.log`) and current snapshot with the resolve fix (`build/native_texhash_control_47s.log`) both rendered 3D and passed the fatal gate. Median FPS over the last six logged windows was 29.8 and 39.65 respectively. The time-based input schedule and different diagnostic output volumes limit the performance comparison.
- Texture-binding profiling recorded 263 ms resolving bindings in one 2 s window (`build/native_p0_stages_48s.log:795`), with 25,684 binding memo misses, 259 imports, zero evictions and zero PSO compilations. A descriptor-hash indexing experiment was removed after the fixed-seed pair showed no gain. Median binding hits over the last six logged windows went from 62.65% to 62.17%, and median FPS from 39.65 to 32.2 (`build/native_texhash_{control,after}_47s.log`). The descriptor-only cache collision predates the current branch.
- The rebuilt current executable passed a fixed-seed 82 s soak and reached the opening night street. `build/native_resolve_visual_frames/frame_0016.png` and `frame_0017.png` show the same camera with and without a diagonal black occluder while the HUD stays visible. A lit road pixel at (80,560) was zero in 12 of 30 sampled street frames. With CP, MMIO and constant-bank rollbacks enabled together, the same pixel never reached zero in 15 candidate street frames (`build/native_resolve_keep_visual_sheet.png`). The MMIO-only rollback also kept that pixel lit in all 13 matched street frames (`build/native_resolve_mmio_visual_sheet.png`).
- The MMIO-only run first logged read `1951` at `build/native_resolve_mmio_visual_50s.log:2255` immediately before `FLIP sub_82419718`. The default run skipped that flip during its first ISR (`build/native_resolve_visual_82s.log:2283-2284`). Raw PPC at `0x82411510–0x82411524` loads `0x7FC86544`, tests bit 0, and calls `0x82419718` when it is set. The host always supplies this bit for the already-scheduled vblank callback. The narrow status read runs even with the legacy register shadow path disabled.
- With the vblank status change and no rollback switches, `build/native_vblank_visual_62s.log:2229-2230` shows the flip called in the first ISR. The run passed and the capture shows driving through traffic (`build/native_vblank_visual_sheet.png` frames 18–33). Frames 16, 17, and 21 still show partial or full 3D blackouts. Camera positions differed after the car started moving, so pixel-count comparisons against the stationary sequence are inconclusive.
- A follow-up pixel trace addressed 1280×720 pixel (800,500) using normalized coordinates (0.6250, 0.6944) on the active display. The 46 s run passed (`build/native_vblank_targeted_46s.log`). The trace did not isolate the draw responsible for the blackout.
- The standalone launcher adopted the configured local build after checking the extracted retail file sizes. Its new ready marker matched the SHA-256 of `build/mcla.exe` at startup. This did not require reinstalling files or importing another engine.

## P0 night-street follow-up

- Resident geometry publishes a hash of the transcoded index bytes. Any vertex or index change invalidates its previous GPU address before publishing new page epochs, and failed uploads still remove metadata for evicted allocations. The run logged real vertex mapping replacements at `build/p0_night_geo_58s.log:133060` onward.
- The 58 s patched run passed the fatal gate, with black geometry still visible in `build/p0_night_geo_sheet.png` (frames 13 and 17). The 50 s run with resident geometry disabled also passed the fatal gate and captured the 3D world black with a visible HUD at frame 19 in `build/p0_night_no_geo_sheet.png`. Disabling the constant-bank hoist and table together also retained black polygons (`build/p0_night_const_sheet.png`, frame 11). Neither cache bypass is sufficient to resolve the street blackout.

## P0 world and final-target pixel comparison

- At render scale 2, `MCLA_BMP_DUMP=1 MCLA_BMP_EVERY=1` now polls the pending readback fence before reserving the next capture. The former path captured presents 1901, 1903 and so on. Both runs at `build/flicker-contiguous-20261211-145221/` and `build/flicker-drive-20261211-145407/` captured 96 adjacent presents. The capture takes no blocking GPU wait and runs only while a BMP capture is pending.
- `tools/flicker_triplets.py` joins BMPs to the sidecar present counter. It checks only adjacent triplets and requires a bright or dark pulse in an otherwise stable 16×16 tile. A synthetic pulse and a moving-neighborhood rejection both passed. No white pulse matched in either game window. The largest dark candidate in the driving run was associated with camera motion across trees and a building edge, as shown in `build/flicker-drive-20261211-145407/dark-candidate-2410.jpg`. The garage and the user-reported object flicker still need targeted captures.

- Opt-in `MCLA_PIXPROBE_COMPARE=1` with `MCLA_BMP_DUMP=1` at render scale 1 captures three source FP16 pixels as the 1280x720 world target resolves to either measured scene address. It waits to capture each point in the rectangle covering its destination coordinate, then joins it with the same-frame final color readback. Unlike the older debug probe, it leaves texture-memo configuration unchanged. Use this mode separately from `MCLA_PIXPROBE=1`.
- The 53 s default-path run passed the fatal gate and reported 112 complete frame triplets. In the verified street witness at present 1750 (comparison sheet `build/p0_night_hdr_comparison.png`), the occluded upper pixel (1140,240) was zero in both FP16 and final 8-bit color. The lower (800,500) was nonzero in both. See `build/p0_night_tiles_53s.log:254936-254938`. This localizes the sampled black region upstream of final post-processing. It does not establish the cause of separate full-scene blackout frames.
- Raw resolve trace for the scene in `build/owner_reports/f9_20261128_130859.txt:28877,28884` shows separate rectangles y=0..512 and y=512..720 resolving to the same FP16 target. The former probe sampled all pixels when the first rectangle resolved; the new coverage mask avoids pairing out-of-rectangle pixels. The 50 s run with `MCLA_RENDER_2STAGE=0` still shows large black regions (for example `build/p0_night_serial_witnesses.png`, present 1296). Changing render scheduling alone did not eliminate the visible corruption.

## P0 depth-path isolation

- The only runtime option changed from the instrumented 53 s default control was `MCLA_NO_STDZ_SHADOW_FIX=1` (with BMP cap 110 instead of 112). The default run produced 79 candidates in 112 samples with the upper witness at (1140,240) black in both FP16 and final color, a lit lower witness and more than 430,000 exact-black pixels. The legacy depth configuration produced zero such candidates in 110 samples and passed the fatal gate. The upper wall and sign are visible again in the matched street captures (`build/p0_night_depth_ab.png` and `build/p0_night_legacy_depth_53s.log`).
- The rollback changes deferred clears, depth bias and depth resolve orientation. Historical cascade A/B evidence records that it also loses correct standard-Z shadows (`docs/ROOT_CAUSE_VALIDATION.md:24363-24379`). The default remains unchanged while the contributing behavior is isolated.
- Delaying a pending depth clear until a draw had depth testing enabled was rejected. Although it produced zero upper-only candidates, the parked-street comparison shows near-black world frames with HUD and a lit strip of road at the bottom. See `build/p0_night_depth_fix_comparison.png` (third row) and `build/p0_night_depth_use_53s.log`. The broad deferral experiment was removed. A single-point zero count is insufficient to promote a fix.
- Applying the full clear immediately to the measured 1280x720 world DSV (color base 1024) was materially better. The 53 s trial passed, with zero upper-only blackout candidates and one lower-only witness at present 1417 after 110 paired samples (`build/p0_night_world_clear_53s.log:208157-208159`). All four standard-Z cascade resolves remained `invert=0` (`build/p0_night_world_clear_53s.log:134778-134838`). The same clear policy failed the 65 s follow-up enabled by default and with frame telemetry: the clear was logged at present 1135 and upper corruption recurred at present 1529 (`build/p0_world_clear_default_65s.log:136855,207858`).

## P0 depth-factor follow-up

- Forcing inversion at the resolve alone retained 77 large-black samples out of 110, including 12 with the upper pixel black. Applying the legacy polygon-offset sign alone gave 7 large-black samples out of 110 and zero upper-black samples. The latter arm still recorded all four shadow cascades as `invert=0`. Both passed the fatal gate (`build/p0_depth_factor_{invert,bias}_53s.log`).
- That cross-run comparison does not establish a bias cause. A fresh same-binary control produced 4 large-black samples out of 110 and zero upper-black samples. A scope limited to the FP16 world color identity yielded 1 large-black sample out of 99, also with zero upper-black samples and no observed eligible sign-change marker. The scoped experiment was removed (`build/p0_depth_bias_{control,world}_53s.log`).
- Resource native misses can now be observed with `MCLA_P0_TRACE_RSC_MISS=1`. The existing handler logs up to four misses at the two raw-PPC-verified invalid-fixup return sites, records the descriptor's range table header and first eight entries, and checks physical allocation containment for the rejected address. The guest return path is unchanged. The two 53 s follow-up runs did not reproduce this fault.
- `MCLA_P0_ALTERNATE_DEPTH_BIAS=1` alternates the two bias policies every 3 seconds within one process. A 72 s run with no scripted throttle produced zero threshold crossings in 61 current-policy and 54 legacy-policy samples taken 0.6–2.8 s after the policy marker. The absence of the defect in both arms prevents a causal attribution. Resolve inversion and the measured world-only bias arm were removed from the source after their tests. The alternate and global bias diagnostics remain opt-in.

## P0 pending depth clear and relocation follow-up

- An experimental pending-clear resolve encoded the clear in the depth surface's existing orientation and preserved its mirror tag. Both matched 63 s runs survived, but the count of captures with more than 430,000 exact-black pixels was 4/112 before and 81/112 after. The after-run street images show broad black areas under and above the car (build/p0_pending_depth_witness.png). The 12 logged pending clears all targeted non-mirrored shadow cascades, so the traces did not establish whether the changed mirrored path contributed. The experiment was reverted and the previous executable restored with its verified launcher hash (build/p0_pending_depth_{before,encoding}_63s.log).
- A 95 s replay with the earlier failure's log level and frame profiling and scripted input reached 3D and passed the fatal gate with zero RSC native miss markers. The relocation fault remains open (build/p0_reloc_original_env_95s.log).

## P0 street pixel trace

- The 46 s F9 pass survived and caught the street blackout. The older report's center sample was lit by the HDR world draw and by the final fullscreen pass (build/owner_reports/f9_20261128_130859.txt:6842-6846,28983-28987). It is a healthy reference for those passes. New captures show that coverage must be compared at the same street coordinate and phase.
- The matched 49 s current and legacy depth runs both passed the fatal gate and reproduced broad black regions. Among captures with more than 390,000 exact-black pixels, the current configuration had three HDR-and-final black samples at road pixel (80,560) out of 38 total samples. The legacy configuration had zero there and 27 HDR-and-final black samples at (1140,240) out of 37 total samples. The PNG pair shows that the black shapes differ, including a horizontal region in the legacy run (build/p0_f9_stdz_pair.png, build/p0_f9_stdz_control_49s.log:210146, build/p0_f9_stdz_legacy_49s.log:190629).
- Pixel (80,504) stayed black in both configurations with zero changes among more than 1,250 successfully sampled HDR world draws per trace. The road 56 pixels below it varied from black to lit between street captures. Use (80,560) for diagnosing the intermittent left-side defect. The borderless window measured 2560x1600 and the scene readback measured 1280x720, so the F9 window parameter (160,1245) maps to scene (80,560).
- With stencil disabled, the 44 s run passed the fatal gate but produced a capture at present 1352 with 903,347 black pixels and black HDR/final readings at both reference points (build/p0_f9_stencil_off_44s.log:187326-187328). The default rendering configuration was retained.

## P0 world depth comparison

- A 49 s diagnostic set the D3D12 depth comparison to ALWAYS only for depth-enabled draws targeting the FP16 world surface at color base 0x400. The gate passed in both same-binary runs. Captures above 390,000 exact-black pixels went from 26/36 with the normal depth test to 0/28 under ALWAYS, but the diagnostic exposed occluded geometry and broke vehicle visibility (build/p0_world_z_{normal,always}_49s.log, build/p0_world_z_always_witness.png). The comparison override was removed.
- Sharing one depth-orientation calculation between the PSO and the backend clear changed where the black region appeared. The 55 s run passed the fatal gate and both unit targets passed, but broad black still occurred in 34/44 captures, with 31 HDR-and-final zeros at (1140,240) and one at (80,560). The review also found that this implementation changed the fallback when the snapshot lacked Z viewport registers. The orientation experiment was reverted and the launcher-verified executable was restored (build/p0_shared_z_55s.log:191802,210440).

## P0 matched road draw

- The 54 s orientation trace passed the fatal gate. It captured 30 broad-black samples out of 43 and zero orientation flips on the traced 1280x720-class DSVs. The source permits relabeling a DSV before a draw that writes no depth, but the trace did not implicate that path in this reproduction. The temporary trace was removed and the launcher-verified executable restored (build/p0_orientation_trace_54s.log:202955).
- A separate 48 s F9 run passed the fatal gate and captured the intermittent road defect at scene pixel (80,560). At presents 1562 and 1581 the corresponding 1,131-index road draw uses VS 42D29A2F7D9A7B89, PS 2BE940982ADCE67B, the same listed texture descriptors, GEQUAL, the same stencil state, and a full 1280x720 viewport and scissor. In the healthy frame the HDR pixel goes from zero to (0.2588,0.2356,0.1720,1). In the broken frame it stays zero through this draw and all 1,392 readable world draws. The PS constant bank hash differs. F9 does not capture per-draw vertex inputs or the DSV value, so depth rejection, pixel discard, and geometry coverage remain candidates (build/owner_reports/f9_20261128_222818.txt:18903-18914, build/owner_reports/f9_20261128_222819.txt:18896-18907, build/p0_exact_road_pair.png).

## P0 alpha-to-mask sample counts

- The matched road pixel shader reads alpha from c26.w and may discard it in both alpha test and alpha-to-mask. Disabling only alpha-to-mask retained an illuminated lower road reference throughout the 53 s capture, while broad black remained in 32 of 45 samples at the upper reference (build/p0_a2m_off_53s.log:196477). A separate bound-constant trace captured alpha 1.0 in the guest snapshot and the uploaded CBV on 18 illuminated matched road draws. It did not catch a dark matched draw (build/p0_f9_road_bank_51s.log).
- The host's one-sample world target represents guest 2x MSAA, verified by the shader captured in build/owner_reports/f9_20261128_223441_ps_2BE940982ADCE67B.hlsl:5. The previous translation used a 1x threshold regardless of guest MSAA. Shader specialization now includes the guest sample code. For guest 2x and 4x, the host sample survives if any guest sample passes alpha-to-mask. The previous guest 1x behavior is preserved. Xenia's per-sample reference is https://github.com/xenia-project/xenia/blob/master/src/xenia/gpu/dxbc_shader_translator_om.cc in CompletePixelShader_AlphaToMask.
- The 63 s run and the P0 audit and XMem LZX checks passed. Black regions still appeared in 24 of 45 road-reference captures. The two HDR-and-final road zeros and one upper zero confirm that the coverage correction alone does not close the visual blocker (build/p0_coverage_samples_63s.log:223137,234138,245400).

## P0 matched road depth test

- A diagnostic changed the hardware comparison to ALWAYS only for the 1,131-index FP16-world draws with road VS 42D29A2F7D9A7B89 and PS 2BE940982ADCE67B. Two same-binary F9 pairs ran in opposite orders and passed the fatal gates. Frames above 390,000 exact-black pixels were 20/20 normal versus 7/20 with the override, then 12/12 normal versus 0/12 with the override. Both pairs still had visible artifacts. The override lets some scenery show through occluding geometry (build/p0_road_compare_pair.png).
- In the first normal arm, the matched road draw failed to write at present 1392 (build/owner_reports/f9_20261128_223921.txt:17958). It wrote at present 1381 in the override arm (build/owner_reports/f9_20261128_223827.txt:18105). The arms use separate GPU frames. The diagnostic was removed from source, kept as build/mcla_p0_road_compare_diagnostic.exe for repeatability, and the launcher-verified default executable was restored.
- RenderDoc replay of build/p0_renderdoc/p0_street_frame1307.rdc confirmed hardware depth rejection at (80,560). The 1,131-index draw at event 8440 had fragment Z 0.981284 against stored Z 0.951860. Stencil, shader discard and backface culling did not reject it. The preceding depth-only draw at event 4454 has no pixel shader and wrote Z 0.951860 to the D24S8 surface. This identifies the upstream writer for the captured frame. Its source command, geometry, and intended visibility are still unverified (build/p0_renderdoc/replay_status.txt:85,92,99).

## P0 opening-street vertex stride

- RenderDoc event 4454 (depth only) and event 6565 (shaded) consume the same 3,048 indices, with identical captured index bytes and matching position data at the 28-byte interval. The vertex buffer view is 40,544 bytes in both draws, exactly 1,448 vertices at 28 bytes each. Event 4454 bound a 24-byte stride and read vertex 1 X as 457285600 instead of 744.248. The wrong interval produced 768 position outliers and depth-writing triangles over the road (build/p0_renderdoc/vb_size_status.txt and indexed_inputs_status.txt).
- The host corrects 24 to 28 before stream normalization and upload only for the measured one-stream, no-PS, zero-color-mask rule with the matching index count, byte length, float3 element and FP16 world color base. The source of the contradictory stride upstream of this draw is still open. The P0 audit (8/8), XMem byte-exact tests, and 53 s street soak passed. No capture exceeded 390,000 exact-black pixels in 21 F9 samples. The previous 52 s normal run had 20/20 above the threshold. Both reference pixels stayed lit in the fixed run (build/p0_depth_stride_53s.log:196259 and build/p0_depth_stride_pair.png).
- Fixed-build RenderDoc frame 1440 replay shows both depth event 4425 and shaded event 6886 using the same vertex resource with stride 28, the same index hash, and normal LessEqual depth testing (build/p0_renderdoc_stride_street/geometry_status.txt:4,6). The local launcher marker was updated and verified against the tested executable.
- A 68 s run passed the fatal gate. The 300 BMPs spanning presents 1376 through 1974 contained no broad blackout or zero at either reference. The existing readback saved alternate presents despite an interval of one, so this sample is not an all-frame image capture. Full GPU captures are generated separately using RenderDoc.
- A full RenderDoc burst captured five consecutive presents, frames 1491 through 1495, with the stride fix active. RenderDoc opened all five capture files successfully (build/p0_renderdoc_burst/verified.txt).

## P0 extended driving regression

- A 115 s scripted test with the stride correction passed the fatal gate, and no resource relocation miss was recorded. The route reached moving street views and an extended turn. Fourteen of 61 samples exceeded 390,000 black pixels, including a loading-transition frame. Later street frames show a black 3D scene with the HUD visible, and a separate frame has a geometric wedge. The opening view remains clear. These screenshots are build/p0_stride_extended_drive_sheet.png. The sample sidecar maps the first late dark frame to present 3203 (build/p0_drive_samples_20261128_230130/bmp_sidecar.csv:47). Final six measured windows were 18.3-28.4 FPS with capture and logging active.
- RenderDoc replay of late-drive frame 3032 showed nonzero HDR input and resolved HDR pixels where the RGBA8 output and swapchain were black. The fullscreen draw at event 15656 read the HDR resolve and had a 1280x720 viewport and scissor. All six post-VS vertices had X=0, so it could not cover the tested pixel. This localizes the captured full-scene failure to a degenerate post-processing draw. Its 36-byte vertex buffer and six-index expansion are recorded for comparison with a healthy frame (build/p0_renderdoc_late_drive/output_chain.txt:14,19 and tonemap_layout_status.txt:14-20).

## 2026-11-29 — P0 long-drive blackout (F-1000)

- **Reproduction variance:** three identical 115 s scripted drives (seed 0x2, vsync off, 120 FPS cap) produced 19/61, 8/64 and 0/64 BMP samples above the 35 %-black threshold. No fix can be A/B-verified until the defect reproduces on demand.
- **Resolve coverage:** every 1280x720 world color resolve covered the full width in two Y bands (0,0,1280,512) and (0,512,1280,720) with skip=0 split=1; depth resolves were full 1280x720. `build/p0_bigresolve_115s.log`.
- **Queue shedding:** all 89,530 durable evictions happened by four seconds into the run (boot/menu); gameplay drops were only legacy no-op SET_RENDER_STATE commands. Shedding is not the visual cause.
- **Captured black frame:** the world HDR target (2953 draws) and its HDR copy were populated while the composite target was black; the composite fullscreen draw had X=0 clip positions and a garbage vertex buffer (`build/p0_renderdoc_late_drive/`).
- **New diagnostics:** `P0-BIG-RESOLVE` / `P0-BIG-DEPTH-RESOLVE` (>=1280x720 resolve rects) and `P0-BLACK-DRAW` (<25 % nonblack per-draw readback after present 2000). Both are opt-in and were silent in the clean 116.7 s run (`build/p0_blackdraw_115s.log`, GATE PASS).
- **Relocation fault reproduced (F-1001):** one 115 s run failed at 00:08:15.400 with 452,467 fatal dispatcher calls. The trace shows descriptor 0xBF9F89C0 with a null range table and name and a poison fixup pointer (0xAAAAAAAA and three other non-addresses); presents stopped at 1402 and only 6 BMPs were written.
- **Retry storm bounded (mitigation):** the resource soft-park returned to the guest 452,466 times and wrote a 484 MB log. `src/kernel/imports.cpp` now prints the fatal diagnostics for calls 1-8 and every 4096, yields 2 ms every 32 retries after 256, and parks the guest thread after 4096 identical retries. The pointer failure itself is still open.
- **Final verification (F-1000 source):** `build/p0_final_115s.log`, `GATE PASS`, 116.8 s, 0 fatal, 0 assert, 0 c0000005, 0 zombie `mcla.exe`; 65/66 BMP samples normal, the one black sample is boot/menu frame 4. Last PERF window 33.1 FPS median, gt100=0. `tools/test_ppc_disasm.py` 16/16 and `tools/test_p0_census.py` 16/16 pass.
- **Resource-fault context ring (F-1002):** `P0-RING` keeps the last 128 file opens/reads (host path, offset, length, got, status, guest LR) and 64 guest allocations in a lock-free ring, plus a 64-byte window at the last RSC descriptor; it dumps on the guest fatal dispatcher or at `MCLA_P0_RING_AT=<secs>`. Timer-dump check: `build/p0_ringtest_8s.log` held 278 file ops and 378 allocations after 5 s.
- **Producer evidence and guards (F-1002):** in the one reproduced fault the fixed inflate buffer at 0xB7B41000 held a 16-byte repeating fill (`00019249 49242492 AD76AD75 AAAAAAAA` twice), the host accepted the head 0x00019249 as a resource image and re-dispatched the guest's PlaceTexture on it, and the fatal followed 1 ms later with type 0x2492 from the same pattern (`build/p0_f9black_115s.log:207101-207155`). `MclaCompleteRscRebaseBeforePlace`, the inflate post-fill branch and the W27 block now refuse the pattern (`RSC-SKIP-POISON`, `W30-POSTFILL-SKIP-POISON`).
- **Guard coverage limit:** 24 scripted runs after instrumentation (4x115 s, 12x45 s, 8x60 s) produced no fatal and no post-fill hit, so the guards are compiled but not exercised at runtime; the guest-side producer that leaves the buffer filled is still unidentified.
- **Latest verification (current source, F-1002 guards):** `build/p0_final3_115s.log`, `GATE PASS`, 116.8 s, 0 fatal, 0 assert, 0 c0000005; 66/66 BMP samples normal (no broad-black frame); last PERF window 32.2 FPS median, gt100=0; guard strings present in `build/mcla.exe`.
- **Streamer inflate probe (F-1003):** `sub_821D5E10` is wrapped on the guest path (host serve is off by default) and samples declared vs produced, input range, return code, LR and the 32 bytes at 0xB7B41000 for every call in the fixed window. `build/p0_infl_test_60s.log` shows sequential 128 KB chunks; `build/p0_infl_final_60s.log` inflated a full 160 KB chunk whose head is `00019249 49242492 00000000 00000000`.
- **Correction:** that head is a legitimate pstream image header (the game continued, GATE PASS). The fatal object was `00019249 49242492 AD76AD75 AAAAAAAA`, so the corruption signature is the words after the header. All guard sites and the probe now require `AD76AD75`/`AAAAAAAA`; the tightened run reports OK 12, BAD 0 (`build/p0_infl_tight_60s.log`).
- **Latest run (F-1003 source):** `build/p0_final4_115s.log`, `GATE PASS`, 116.7 s, 0 fatal/assert/c0000005, 64/65 BMP samples normal (the one broad sample is boot frame 3), 34.3 FPS median, gt100=0, inflate probe OK 12 / BAD 0.
- **Tightened-probe hunt:** 8 x 90 s scripted drives with the post-header corruption criterion produced 0 `P0-INFLATE-FIXED-BAD`, 0 fatal and 0 crash (`build/p0_inf_02*_90s.log`); the probe reported OK 12 per run. The producer of the post-header AD76AD75/AAAAAAAA words is still unidentified.
- **Boot 0xC0000005 (F-1004):** the two crashes symbolize to `Memory::Translate` (`src/kernel/memory.h:218`) via `MmGetHostAddress` (`src/kernel/memory.cpp:283`), writing guest offset 0x829E0000. `VirtualQuery` on `base+0x829E0000` reports MEM_COMMIT/PAGE_READWRITE in all 10 x 8 s runs, so the crash page is normally writable; the window branch/base in the crashing runs was not captured.
- **Latest run (F-1004 source):** `build/p0_final5_115s.log`, `GATE PASS`, 116.5 s, 0 fatal/assert/c0000005, 66/66 BMP samples normal, 32.8 FPS median, gt100=0, inflate probe OK 12 / BAD 0.
- **Crash-log artifact (F-1005):** `EarlyVeh` was overwriting `crash_log_early.txt` for benign exceptions (0x406D1388 thread naming, 0xE06D7363 C++ EH, 0x40010006 debug print), losing the real faults. The handler now ignores those codes; the MEM-WINDOW branch/base/state/protect are stored in globals, flushed at init and printed in the VEH record (`mem_window base=... branch=... state=... protect=...`).
- **Boot stress (F-1005 source):** 10 x 8 s back-to-back boots, all GATE PASS, no real fault, `MEM-WINDOW-ALLOC base=100000000 err=0`, probe page MEM_COMMIT/PAGE_READWRITE; the crash log was not overwritten (mtime stayed at 03:10:52).
- **Tightened-probe hunt #2:** 8 x 90 s scripted drives produced 0 `P0-INFLATE-FIXED-BAD`, 0 fatal; with the earlier 8 runs that is 16 tight-criterion runs without a hit. The post-header AD76AD75/AAAAAAAA producer remains unidentified.
- **Latest run (F-1005 source):** `build/p0_final6_115s.log`, `GATE PASS`, 116.6 s, 0 fatal/assert/c0000005, 66/66 BMP samples normal, 35.5 FPS median, gt100=0, inflate probe OK 12 / BAD 0, 0 zombie.
- **Combined hunt/stress #3:** 10 x 90 s rapid runs after the F-1005 build produced 0 `P0-INFLATE-FIXED-BAD`, 0 fatal, 0 crash (every run `GATE PASS`; `crash_log_early.txt` absent after each). Tight-criterion total is now 26 runs without a hit, and rapid 90 s boots are 2 crashes in 28 runs (both before the VEH filter).
- **Deterministic capture validated (F-1006):** `MCLA_F9_FORCE_AT=200` armed the in-engine probe and wrote `build/owner_reports/f9_20261129_041115.txt` (+PNG): present=200, 1353 draws contain the sampled pixel, 1 changed it, and each row carries viewport/scissor/depth/blend and before/after values. The black-frame auto-arm calls the same path.
- **Varied schedules:** four 115 s drives with AUTOENTER at 14..24/74, 12..26/60, 13..27/80 and 10..28/70 all passed the gate, 0 fatal, 0 probe hit, no broad-black sample (variant 1 has only the boot-menu frame).
- **Latest run (F-1006 source):** `build/p0_final7_115s.log`, `GATE PASS`, 116.7 s, 65/66 BMP samples normal (the one broad sample is boot frame 0), 32.1 FPS median, gt100=0, inflate probe OK 12 / BAD 0, no auto F9 (no black census).
- **Instrumentation-off A/B (F-1007):** 6 x 115 s varied drives with `MCLA_NO_P0_INSTR=1` and 6 with instrumentation on all passed the gate with no street blackout and no fatal; the only broad samples are loading/menu frames (`p0_off_044031_3_bmp/d3d12_frame_0002.bmp` is a LOADING screen). Since 23:48 the street blackout has not appeared in 26 consecutive 115 s drives.
- **Blackout reproduction status:** the two real blackout runs (19/61 at 23:01, 8/64 at 23:48) remain the only evidence; no rendering change in the later window is known to touch the composite pass. The F9 auto-capture (validated in F-1006) is armed and will fire on the next broad-black census.
- **Longer drives and load stress (F-1008):** 4 x 180 s varied drives (114-116 samples each) and 1 x 180 s drive under six busy-loop CPU burners (114/114 normal) produced no street blackout and no fatal. Total since 23:48: 31 consecutive drives (26 x 115 s + 5 x 180 s), including instrumentation-off and CPU-load arms, without the defect.
- **Old-binary A/B (F-1009):** `build/mcla_before_p0_rect_snapshot.exe` (11/28 22:53) ran the same 180 s script, reached the street and was clean (106/106 normal). `build/mcla_p0_road_compare_diagnostic.exe` (22:37) stayed in the title/garage menus (its broad/black frames are menus), so it cannot serve as a reproduction arm. The exact 23:47 build is not available and the tree is uncommitted, so a source-level bisect across that window is not possible.
- **Old-arm batch (F-1010):** the 22:53 backup ran 4 x 180 s on the same route and produced 4 x 115/115 normal samples (street reached in every run). Its `crash_log_early.txt` writes are the benign 0x406D1388 thread-name exception (pre-F-1005 handler). The street blackout has now not appeared in roughly 35 drives across two build arms.
- **300 s drives (F-1011):** the scale-1 run (301.7 s, AUTOENTER 12..26, HOLD at 40 s) produced 205/205 normal samples and passed the gate; the scale-2 run also passed but wrote no BMP files (the capture path needs a bound back-buffer readback that is absent on that path), so the scale-2 visual arm is unmeasured.
- **Scale-2 BMP gap (F-1012):** the writer lived inside `ReportDrawReadback`, reached only through the per-draw readback (`RecordDrawReadback` returns at `RenderScale()>1`).
- **Scale-2 capture fixed (F-1013):** `QueuePresentBmpCapture`/`CompletePresentBmpCapture` copy the swap-chain back buffer into a dedicated READBACK buffer at present time and write the BMP after the fence; the scale-1 path is unchanged. An 8 s scale-2 run wrote 9 BMPs at 1280x720, one per 600 ms. The same capture scans for black and arms F9 (`P0-BMP-BLACK`).
- **First scale-2 300 s drive (F-1014):** `build/p0_s2_062734_1_300s.log` GATE PASS, 210 BMP samples (207 normal; the 3 non-normal are the loading/menu frames just past the skip), F9 armed twice on those loading frames (reports at presents 1242 and 1400). The detector now requires present >= 2500 before arming.
- **Scale-2 follow-up (F-1015):** two 300 s drives with the raised threshold produced 209 and 208 samples (208/209 and 207/208 normal; the single non-normal sample in each is the loading/menu transition) and no F9 report. The scale-2 visual arm is now usable; no street blackout at either resolution.
- **Menu-varied scale-2 drives (F-1016):** holding Left/Down/Right from 10 s changed the early path but produced no street blackout in three more 300 s drives (208/210, 209/210, 210/211 normal; the rest are loading/menu frames). Six scale-2 300 s drives and ~45 drives overall since 23:48 remain clean of the defect.
- **Street blackout reproduced at last (F-1017):** a 600 s scale-2 drive (presents ~9440-9951) produced 7 broad and 2 black samples and armed F9 three times (`build/owner_reports/f9_20261129_072304/072329/072331.txt`). The first report: 2519 draws contain the sampled pixel but none changed its RT0 texel, so the value comes from a clear or a bypassed composite.
- **Zero-emulation stage 1:** `MCLA_KEEP_CP_EMULATION`, `MCLA_KEEP_MMIO_EMULATION` and `MCLA_KEEP_X_SPLIT` are deleted; `s_noCpEmu`/`s_noMmioEmu` are `constexpr true`, `KeepXSplitBehavior()` is `constexpr false`, so the CP, MMIO and X-split emulation branches are unreachable and dead-code-eliminated. Verified: scale-1 60 s and scale-2 60 s gates pass, scale-2 BMP 27/27 normal.
- **Open:** the composite-pass visual cause and the producer of the poison descriptor. RenderDoc per-frame capture drifts from the BMP timeline because each capture freezes the target; the next step is a present-keyed or arm-on-black capture.

## P0 follow-up on the W32 redispatch and F9 controls

- The fatal path at `build/p0_f9black_115s.log:207149-207151` invoked W32 guest placement on the repeated 16-byte record printed at line 207109. The old rebase helper could reject that record and return to W32, which then still called guest placement. The W32 walk now rejects the record before chasing its child pointers or redispatching. A host fixture in `build/p0_w32_window_test.cpp` exercised the guard with the logged words, a nonmatching control with the same first two words, and an incomplete read. This verifies the consumer decision. The source of the repeated bytes is still under investigation.
- The F9 report and PNG for scale 1 present 3267 (`build/owner_reports/f9_20261129_080441.*`) show the street behind the pause menu. Scale 2 present 8519 (`f9_20261129_080233.*`) shows the HUD over black. At (640,360) the report counted 1108 intersecting viewport/scissor draws and zero RT0 texel changes. The comparative image is `build/p0_f9_session_comparison.png`.
- A RenderDoc capture triggered after BMP 19 at present 2538 captured frame 2541. The trigger image in `build/p0_renderdoc_on_black_20261129_134327/trigger.png` shows the loading screen. A black-pixel threshold and a minimum present number alone do not distinguish this transition from street blackout.

## 2026-11-29 14:00 — scale-1 composite rect audit (graphics investigation only)

Scope: investigation and one opt-in probe in `src/render_thread.cpp`. No build, no game launch
(Codex remains the only build/boot operator); the runs below were started before that split.

- **Failing draw named at scale 1.** In the same binary (`build/mcla.exe` sha256
  `095922a98b4e…`, mtime 07:54:59) the route in the P0 table reached the street and produced
  65 BMP samples, one of them 100 % black (`bmp=35`, present 2692) and one at 57.8 %
  (`bmp=7`). `P0-BLACK-DRAW` fired at that present for both shapes present in the frame:
  6-vertex stride-36 draws and 3-vertex `prim=8` rect draws
  (`build/p0_f9_3267_115s.log:385352-385359`). The scale-1 auto-arm at
  `src/render_thread.cpp:7131-7138` then wrote `build/owner_reports/f9_20261129_080423.*`,
  so no `MCLA_F9_FORCE_AT` is needed to capture this defect.
- **The composite rect is the pass that stops covering.** In the black frame the final
  full-screen draw `#1427` (`prim=08`, 3 vertices, VS `5CFA054D2FD125F8`, PS
  `101533F473570A4F`, rt 1280x720, viewport and scissor 0,0 1280x720) leaves the sampled
  texel at `rgba8(0,0,0,255)` (before == after, `changed=0`). In the healthy frame of the
  same run `#1632` is the same draw shape and writes `rgba8(36,29,19,255)`
  (`build/p0_audit_f9_2693/f9_20261129_080423.txt` vs `f9_20261129_080441.txt`; D3D12 draw
  record at `src/d3d12_backend.cpp:9520-9556`, report writer at `:14966-14984`). The HDR
  resolve feeding it is populated in both frames, so the failure is coverage, not colour.
- **The rect vertices are degenerate, not late.** Healthy rect VBs carry
  `v0 = (-1, 1, 0.1)` in the first three floats (`build/p0_f9_3267_115s.log:135296`,
  marker `DRAW-CP-VERTEX`, `vbSize=108 stride=36`). The captured failing frame carries
  `(0,0,0)`, `(0,0,0)`, `(0,320,184)` in the same lanes, i.e. every x equal, a zero-area
  rect, plus values that belong to a different rect
  (`build/p0_renderdoc_late_drive/tonemap_layout_status.txt`).
- The earlier snapshot comparison only covered CP-created commands. Native immediate draws are built separately in `src/gpu_native_hooks.cpp`, and their snapshot length was zero. Absence of a mismatch in those runs does not test native draw lifetime. The native producer now captures the 3-vertex slot-95 rectangle at the guest BeginVertices return address. The scale-1 run `build/p0_native_rect_ownership_115s.log` logged 108 captured bytes, survived the 115-second route, and produced 65/65 normal BMPs. This run alone cannot establish causation for the intermittent defect.
- **Bounded probe added (opt-in, `MCLA_P0_RECT_TRACE=1`).** `src/render_thread.cpp:4623-4666`
  logs one line per single-rect draw with `seq`, `vb`, `size`, `stride`, `idxOff`, the
  position element offset/destination, the snapshot byte count, the three sampled positions
  and the first nine dwords of vertex 0. It prints the first 32 degenerate rects and then
  every 256th, and 8 healthy rects then every 4096th, so a 115 s run stays small. It tells
  apart "guest wrote a zero-area rect" from "we decoded/read the wrong lane".
- **Evidence kept:** `build/p0_audit_f9_2693/` (both F9 text reports, both PNGs),
  `build/p0_f9_3267_115s.log`, `build/p0_rect_snapshot_drive_115s.log`. The BMP folders from
  overlapping runs are `build/p0_rect_snapshot_drive_frames_MIXED_MULTIRUN` and are labelled
  mixed on purpose: a scale-1 and a scale-2 run overlapped and reused `d3d12_frame_NNNN.bmp`
  names, so those files are not attributable per run.
- **Open:** whether the degenerate rect comes from the guest producer or from our
  copy timing, and the same question for the scale-2 presents (8519, 9440-9951). The probe
  answers it on the next reproduction; no geometry substitution was added.

## 2026-12-11 - playable time-trial vertical slice (host challenge)

- New `src/race/` module (pure course model, guest-pose runtime, Win32 layered overlay). `F6`
  authors a gate at the real car position, `Shift+F6` undoes, `Shift+F7` clears, `F7` arms or
  restarts, `F10` hides the overlay. Gates must be crossed in order with swept segment/circle
  tests; the last gate is the finish; the best time persists in `<cacheRoot>/race/course.txt`.
- Ground pose: `0x8286D804 + 0x10A0` is the menu-camera vector and is empty while driving. A
  224-sample free-roam capture (`build/race-layout-20261211-193726/drive/race_positions.csv`) has
  0 populated `game_*` and 224 populated `car_*` triples, so the default is the vehicle chain
  `[0x8288DCF8] + 0x14 -> entity, entity + 0x90 -> matrix, +0x30 position`; `MCLA_RACE_POSE=game`
  forces the menu camera.
- The built-in Highland Cut route is measured (captured at 70.01-79.88 s from that CSV, replayed
  through `SweptGateCrossing` with all six gates asserted). It loads when no saved course exists;
  `MCLA_RACE_BUILTIN=0` disables it.
- A separate live session loaded and armed it (`build/highland-finish-20261211-195615/drive/run.log`:
  `RACE-LOAD builtIn=Highland Cut gates=6`, `RACE-ARM gates=6 startInside=0`); no completed lap is
  logged yet. The standalone `race_course_test` prints `RACE-COURSE-TEST PASS`.
- Details, controls and the manual test plan: `docs/evidence/RACE_TIME_TRIAL.md`; ledger `F-1020`.
