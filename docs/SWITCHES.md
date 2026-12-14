# Environment switches and in-game cvars (MCLA PC)

Generated from `src/**` (excluding `generated/`, `third_party/`, `.research/`) on 2026-11-24. 379 environment switches, 61 registered cvars. Default is the behaviour when the variable is unset. Descriptions are from the code comment or the call site; where the code has no comment the row says so. Line numbers are the first read site (plus `(+N)` for more sites). Switches are read with `std::getenv`; the cvars are stored in `build/cache/mcla.toml`.

## Most useful for players

| Setting | Env (overrides on start) | In-game cvar (mcla.toml) | Default | Accepted values | When it applies |
|---|---|---|---|---|---|
| Display mode | `MCLA_DISPLAY_MODE` | `display_mode` | `windowed` | `windowed`, `fullscreen`, `borderless`, `borderless_fullscreen` | not stated in cvar text; env read at `app.cpp:157` |
| Window size | `MCLA_WINDOW_W` + `MCLA_WINDOW_H` (both needed) | none | 1280x720 (`app.h:87`) | W 640..7680, H 480..4320 | startup only (`app.cpp:691`) |
| Render scale | `MCLA_RENDER_SCALE` | `resolution_scale` | 1 | 1, 2, 3 | next start (cvar text) |
| VSync | `MCLA_VSYNC` | `vsync` | false | `1` / `0` | live toggle (cvar text) |
| FPS cap | `MCLA_FPS_CAP` (also `MCLA_FPS_LIMIT`, fallback) | `mcla_fps` | 60 | -1 = stock 30 Hz; 0 = uncapped; 1..240 = cap | no timing note in cvar text |
| Motion blur | `MCLA_MOTION_BLUR` | `mcla_motion_blur` | true | `0` / `1` | live toggle (cvar text) |
| LOD distance | `MCLA_LOD_SCALE` | `mcla_lod_scale` | 1.0 | float (0, 16] | next start (cvar text) |
| Profile name | `MCLA_PROFILE_NAME` | `mcla_profile_name` | `SWA` | text, sanitised | startup only |
| Also useful | `MCLA_AMBIENT_OCCLUSION`, `MCLA_SHADOWS`, `MCLA_INTRO=skip`, `MCLA_BTN_PROMPTS_PS` | `mcla_ambient_occlusion`, `mcla_shadows`, `mcla_intro`, `mcla_button_prompts` | on / on / normal / auto | see cvar table | see cvar table |

Env vars are consumed once at startup by `BridgeLauncherEnvToCvars` (`src/app.cpp:144`); the cvar then wins for the rest of the session. Some env names are cleared after the bridge runs (e.g. `MCLA_FPS_CAP`, `MCLA_MOTION_BLUR`), so the menu owns them.

## Launcher bridge and dev-switch seeds (11)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_NO_MENU_ENV_BRIDGE` | app.cpp:73 | skip the launcher env -> cvar bridge at startup | see site | see description |
| `MCLA_NO_MENU_DISPLAY_APPLY` | app.cpp:81 | skip applying display settings from env at startup | see site | see description |
| `MCLA_DEV_NOAO` | app.cpp:196 app.cpp:317 wave3_guards.cpp:86 | seeded by the app from the AO cvar; wave3 dev-switch reads it (set = AO off) | see site | see description |
| `MCLA_DEV_NOSHADOWS` | app.cpp:197 app.cpp:322 wave3_guards.cpp:88 | seeded by the app from the shadows cvar; wave3 dev-switch reads it (set = shadows off) | see site | see description |
| `MCLA_BTN_PROMPTS_FIX` | app.cpp:247 app.cpp:248 app.cpp:327 (+3) | internal bridge flag (set = do not re-derive prompt mode from cvar) | see site | see description |
| `MCLA_SKIP_INTRO_MASK` | app.cpp:261 app.cpp:333 wave3_guards.cpp:317 | internal: app sets 1/0 for the wave3 intro guard | see site | see description |
| `MCLA_DEV_NORACESHADOWS` | wave3_guards.cpp:75 | set = race shadows off (game dev switch noraceshadows) | see site | see description |
| `MCLA_DEV_FASTVEHSHADOWS` | wave3_guards.cpp:77 | set = fast car shadows (game dev switch) | see site | see description |
| `MCLA_DEV_NOIMPPOSTORS` | wave3_guards.cpp:79 | set = impostors off (game dev switch) | see site | see description |
| `MCLA_DEV_NOFSBLUR` | wave3_guards.cpp:81 | set = fullscreen blur off (game dev switch) | see site | see description |
| `MCLA_NO_DEV_SWITCH_HOOK` | wave3_guards.cpp:160 | 1 = disable the dev-switch hook entirely | see site | see description |

## Profile / sign-in (3)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_PROFILE_NAME` | app.cpp:148 app.cpp:154 app.cpp:284 (+1) | synthetic local profile name (sanitised); overrides cvar mcla_profile_name at startup | see site | see description |
| `MCLA_NO_SIGNIN` | imports.cpp:1769 | 1 = skip sign-in (synthetic local profile used) | env check fails (needs `1`) | `1` |
| `MCLA_NO_SAVE_BACKUP` | xam.cpp:410 | 1 = disable save backup | env check fails (needs `1`) | `1` |

## Logging (2)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_LOG_LEVEL` | app.cpp:436 d3d12_backend.cpp:10245 d3d12_backend.cpp:10921 (+3) | log level 0..6 (0 trace .. 6 off); unset = Off; 2 = full census | see site | see description |
| `MCLA_QUIET` | logging.h:28 | 1 = console sink critical-only (no console output) | see site | see description |

## F9 probe (7)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_NO_F9_PROBE` | app.cpp:885 | 1 = disable the F9 click probe entirely | env check fails (needs `1`) | `1` |
| `MCLA_F9_AUTO_MS` | app.cpp:964 | first automatic F9 click after N ms | built-in value | number (see description) |
| `MCLA_F9_AUTO_EVERY_MS` | app.cpp:966 | repeat the automatic F9 click every N ms (max 40 fires) | built-in value | number (see description) |
| `MCLA_F9_AUTO_X` | app.cpp:983 | X coordinate(s) for automatic F9 clicks; comma list cycles per fire | see site | see description |
| `MCLA_F9_AUTO_Y` | app.cpp:984 | Y coordinate(s) for automatic F9 clicks; comma list cycles per fire | see site | see description |
| `MCLA_F9_DEPTHONLY` | d3d12_backend.cpp:9689 | 1 = F9 probe also lists depth-only passes (shadow casters) | env check fails (needs `1`) | `1` |
| `MCLA_F9_VPFRAC` | d3d12_backend.cpp:9698 | 1 = F9 probe offscreen RTs use the same fraction of the draw viewport | env check fails (needs `1`) | `1` |

## Display and window (29)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_DISPLAY_MODE` | app.cpp:157 app.cpp:168 app.cpp:290 (+3) | windowed | fullscreen | borderless | borderless_fullscreen; overrides cvar display_mode | see site | see description |
| `MCLA_VSYNC` | app.cpp:170 app.cpp:172 app.cpp:295 (+1) | 1/0 = D3D12 present vsync on/off; overrides cvar vsync | see site | see description |
| `MCLA_HDR_PAPER_WHITE` | `src/d3d12_backend.cpp` | Paper-white luminance for the HDR10 output, in nits | 250 nits | 80–480 with `MCLA_HDR=1` and an active HDR10 swapchain |
| `MCLA_RENDER_SCALE` | app.cpp:174 app.cpp:180 app.cpp:308 (+2) | internal render scale 1..3 (other values ignored); overrides cvar resolution_scale | built-in value | number (see description) |
| `MCLA_AMBIENT_OCCLUSION` | app.cpp:182 | 0 = AO off, any other value = on; overrides cvar mcla_ambient_occlusion | env check passes (`0` skips it) | `0` |
| `MCLA_SHADOWS` | app.cpp:188 | 0 = guest shadows off, any other value = on; overrides cvar mcla_shadows | env check passes (`0` skips it) | `0` |
| `MCLA_MOTION_BLUR` | app.cpp:199 app.cpp:204 wave3_menu.cpp:765 | 0 = blur off, other = on; applied once at startup, then env is cleared (menu owns it) | env check passes (`0` skips it) | `0` |
| `MCLA_LOD_SCALE` | app.cpp:232 app.cpp:239 app.cpp:312 (+1) | guest LOD distance scale, float in (0,16]; invalid -> 1.0 | built-in value | number (see description) |
| `MCLA_BTN_PROMPTS_PS` | app.cpp:241 app.cpp:249 app.cpp:328 (+1) | 1 = PlayStation glyphs, 0 = Xbox glyphs; overrides cvar mcla_button_prompts | see site | see description |
| `MCLA_INTRO` | app.cpp:251 app.cpp:260 app.cpp:332 (+1) | normal | skip (fast is treated as normal); overrides cvar mcla_intro | see site | see description |
| `MCLA_SKIP_INTRO` | app.cpp:259 app.cpp:259 app.cpp:334 (+1) | 1 = skip intro (same effect as MCLA_INTRO=skip) | see site | see description |
| `MCLA_NO_RENDER_2STAGE` | app.cpp:263 app.cpp:268 app.cpp:340 (+1) | 1 = serial render pipeline instead of two-stage (two-stage default ON since 2026-11-24) | see site | see description |
| `MCLA_RENDER_2STAGE` | app.cpp:264 app.cpp:267 app.cpp:339 (+1) | 1 = explicit two-stage render pipeline on (already the default) | see site | see description |
| `MCLA_WINDOW_W` | app.cpp:691 | initial window width 640..7680; only applied together with MCLA_WINDOW_H (default 1280x720) | built-in value | number (see description) |
| `MCLA_WINDOW_H` | app.cpp:691 | initial window height 480..4320; only applied together with MCLA_WINDOW_W | built-in value | number (see description) |
| `MCLA_NO_FORCE_FOCUS` | app.cpp:742 | set = do not force window focus at startup | env check passes (`1` skips it) | `1` |
| `MCLA_LEGALS_STATE` | app.cpp:816 | debug override of the legal-screen state | env check fails (needs `1`) | `1` |
| `MCLA_LEGALS_FIX` | app.cpp:841 | legal-screen fix path (value read by code; see site) | env check fails (needs `1`) | `1` |
| `MCLA_SMALL_FS_SWAP` | d3d12_backend.cpp:1548 | small fullscreen swap option (value read by code) | see site | see description |
| `MCLA_NO_EXCLUSIVE_FS` | d3d12_backend.cpp:1624 | 1 = never use exclusive fullscreen (borderless instead) | see site | see description |
| `MCLA_NO_GAMMA_LUT` | d3d12_backend.cpp:2237 | 1 = disable the gamma LUT | env check fails (needs `1`) | `1` |
| `MCLA_DIRECT_BACKBUFFER` | d3d12_backend.cpp:7770 d3d12_backend.cpp:7822 | 1 = render directly to the backbuffer | env check fails (needs `1`) | `1` |
| `MCLA_D32_DEPTH` | d3d12_backend.cpp:10358 | 1 = use the D32 depth format | env check fails (needs `1`) | `1` |
| `MCLA_RENDERER` | gpu_native_hooks.cpp:148 | renderer selection override (cvar renderer_mode is the menu form) | see site | see description |
| `MCLA_NO_CLIPEXT` | render_thread.cpp:8063 | 1 = restore the window-extent bake (pre-MD-33) | env check fails (needs `1`) | `1` |
| `MCLA_HIDE_LEGALS` | render_thread.cpp:9633 | hide legal screens (value read by code) | env check fails (needs `1`) | `1` |
| `MCLA_LEGALS_PROBE` | wave3_guards.cpp:343 | legals probe (debug) | see site | see description |
| `MCLA_ASPECT_FIX` | wave3_polish.cpp:169 | 1 = guest aspect-ratio fix | see site | see description |
| `MCLA_ASPECT_WIDTH` | wave3_polish.cpp:179 | guest aspect width override (value read by code) | built-in value | number (see description) |
| `MCLA_WIDESCREEN` | d3d12_backend.cpp:239 | 1 = Hor+ widescreen: guest aspect 0x8201E7EC := mcla_aspect_ratio (auto = window) and scanout fills that aspect (docs/evidence/WIDESCREEN.md) | env check fails (needs `1`) | `1` |
| `MCLA_WIDESCREEN_HUD` | wave3_polish.cpp:167 | 0 = keep the swf HUD/menus anamorphic (stretched) under MCLA_WIDESCREEN; default squeezes them into a centered 16:9 area | on with MCLA_WIDESCREEN | `0` |
| `MCLA_TITLECAM_LOG` | wave3_polish.cpp:226 | 1 = title camera log | see site | see description |

## Timing, FPS and threads (20)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_FPS_CAP` | app.cpp:208 app.cpp:228 frame_timing_ports.cpp:132 (+2) | integer 1..240 = cap; "uncapped" = no cap; negative = stock 30 Hz; overrides cvar mcla_fps | see site | see description |
| `MCLA_NO_FPS_UNLOCK` | app.cpp:209 frame_timing_ports.cpp:124 | 1 = keep stock 30 Hz timing (no FPS unlock at all) | see site | see description |
| `MCLA_NO_MT_BURSTS` | d3d12_backend.cpp:1295 | 1 = disable multithreaded burst recording | see site | see description |
| `MCLA_MT_WORKERS` | d3d12_backend.cpp:1306 | worker-thread count for MT recording (integer) | see site | see description |
| `MCLA_MOVIE_PUMP_GATE` | gpu_device.cpp:22307 | movie render-pump gate fix (default ON; 0 = off) | env check passes (`0` skips it) | `0` |
| `MCLA_NO_WW_THREAD` | render_thread.cpp:511 | 1 = no write-watch thread | env check passes (`1` skips it) | `1` |
| `MCLA_NO_PRESENT_WW_ASYNC` | render_thread.cpp:520 | 1 = present write-watch synchronous | env check passes (`1` skips it) | `1` |
| `MCLA_MT_PREP` | render_thread.cpp:1241 | MT prep switch (value read by code) | env check fails (needs `1`) | `1` |
| `MCLA_NO_MT_PREP` | render_thread.cpp:1242 render_thread.cpp:9567 | 1 = disable MT prep | env check fails (needs `1`) | `1` |
| `MCLA_MT_RECORD` | render_thread.cpp:9669 | 1 = MT recording with 8 threads | env check fails (needs `1`) | `1` |
| `MCLA_FPS_LIMIT` | frame_timing_ports.cpp:150 | fallback FPS target integer (clamped -1..240), used when MCLA_FPS_CAP is unset | see site | see description |
| `MCLA_NO_PHYSICS_DT` | frame_timing_ports.cpp:161 | 1 = disable physics dt scaling | see site | see description |
| `MCLA_NO_RING_WAKE` | frame_timing_ports.cpp:166 | 1 = disable ring wake | see site | see description |
| `MCLA_NO_CHECKPOINT_SWEEP` | frame_timing_ports.cpp:178 | 1 = disable checkpoint sweep | see site | see description |
| `MCLA_NO_CHECKPOINT_FADE` | frame_timing_ports.cpp:183 | 1 = disable checkpoint fade | see site | see description |
| `MCLA_NO_BTN_LATCH` | frame_timing_ports.cpp:187 | 1 = disable button edge latch | see site | see description |
| `MCLA_PUMP_SLEEP_MAX_MS` | frame_timing_ports.cpp:1068 | integer cap for pump sleep in ms | see site | see description |
| `MCLA_MAINWAIT_BOUND_MS` | imports.cpp:3532 | bound in ms for the main-thread wait | built-in value | number (see description) |
| `MCLA_NO_TSBUNDLE` | imports.cpp:8439 | 1 = disable TS bundle clock | env check fails (needs `1`) | `1` |
| `MCLA_VBLANK_PRECISE` | imports.cpp:8505 | precise vblank timing switch (value read by code) | env check passes (`0` skips it) | `0` |

## Audio and input (12)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_NO_VEH_REENTRY_GUARD` | boot_host.cpp:3227 | 1 = disable the VEH re-entry guard | see site | see description |
| `MCLA_KEY_BYTEWISE` | render_thread.cpp:2309 | 1 = bytewise key hashing | env check fails (needs `1`) | `1` |
| `MCLA_AUDIO_GAIN` | audio.cpp:229 | audio output gain, float (default 0.8) | built-in value | number (see description) |
| `MCLA_NO_ADAPTIVE_AUDIO` | audio.cpp:323 | 1 = disable adaptive audio | see site | see description |
| `MCLA_NO_MMCSS` | audio.cpp:456 | 1 = do not register the MMCSS audio thread class | see site | see description |
| `MCLA_LEGACY_XMA_MMIO` | audio.cpp:689 | 1 = legacy XMA MMIO path | see site | see description |
| `MCLA_NO_AUDIO_MIXER_PRIO` | audio.cpp:854 | 1 = disable audio mixer priority | see site | see description |
| `MCLA_ALERT_INPUT` | port_voice_input.cpp:495 xam.cpp:1968 | alert input switch (value read by code) | env check fails (needs `1`) | `1` |
| `MCLA_KEYBOARD_ALL_PORTS` | xam.cpp:1778 | 1 = keyboard on all ports | env check passes (`0` skips it) | `0` |
| `MCLA_INPUT_PROBE` | xam.cpp:1795 | input probe (debug) | env check fails (needs `1`) | `1` |
| `MCLA_KEYSTROKE_QUEUE` | xam.cpp:1823 | keystroke queue switch | built-in value | number (see description) |
| `MCLA_INPUT_STATE_LOG` | xam.cpp:2207 | input state log | env check fails (needs `1`) | `1` |

## Performance (opt-out kill switches and memos) (58)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_NO_LEAN_COPY` | app.cpp:271 app.cpp:275 app.cpp:350 (+1) | 1 = old per-draw copy path instead of lean copy | see site | see description |
| `MCLA_ASSET_CACHE` | asset_cache.h:48 | asset cache switch (see site) | see site | see description |
| `MCLA_NO_WRITE_WATCH` | boot_host.cpp:1048 render_thread.cpp:496 render_thread.cpp:3720 (+3) | 1 = disable guest write-watch (dirty tracking) | see site | see description |
| `MCLA_PERF_STAGES` | d3d12_backend.cpp:49 gpu_native_hooks.cpp:1164 render_thread.cpp:279 | per-stage render timing log (measurement only) | env check fails (needs `1`) | `1` |
| `MCLA_PERF_FRAMES` | d3d12_backend.cpp:56 | 1 = per-frame perf rows | env check fails (needs `1`) | `1` |
| `MCLA_NO_RESOLVED_MIPS` | d3d12_backend.cpp:1706 | 1 = disable the resolved-mip path | env check fails (needs `1`) | `1` |
| `MCLA_NO_CPUEXPAND_MIPS` | d3d12_backend.cpp:3814 | 1 = disable CPU mip expansion | env check fails (needs `1`) | `1` |
| `MCLA_NO_PLACED_TEX` | d3d12_backend.cpp:4006 | 1 = disable placed-resource textures | env check fails (needs `1`) | `1` |
| `MCLA_NO_PLACED_GEO` | d3d12_backend.cpp:1054 | 1 = persistent geometry buffers go back to one committed resource each + one-at-a-time LRU eviction (pre-2026-11-30 streaming path, see `docs/evidence/STREAMING_HITCHES.md`) | env check fails (needs `1`) | `1` |
| `MCLA_BC_UPLOAD` | texture_decode.cpp:890 | 1 = upload DXT1/DXT2_3/DXT4_5 (+`_AS_16_16_16_16`) and DXT5A as native BC1/BC2/BC3/BC4 instead of CPU expand to RGBA8/R8 (opt-in: verified correct, A/B showed no FPS gain, `docs/evidence/TEXTURE_BC_UPLOAD.md`); `MCLA_BC_UPLOAD_VERIFY=1` (+`MCLA_BC_UPLOAD_VERIFY_N`, default 64) decodes the uploaded BC blocks and compares with the old RGBA8 per mip (`BC-VERIFY`); `MCLA_TEX_IMP_DIAG=1` also logs `TEX-FMT-CENSUS` | off (CPU expand) | `1` |
| `MCLA_NO_SRV_TABLE_CACHE` | d3d12_backend.cpp:5481 | set = disable the SRV table cache (A/B kill switch) | env check fails (needs any value) | any value |
| `MCLA_NO_TEXBIND_SKIP` | d3d12_backend.cpp:5615 d3d12_backend.cpp:5765 d3d12_backend.cpp:5968 (+1) | 1 = do not skip redundant texture binds | env check fails (needs `1`) | `1` |
| `MCLA_NO_FASTBANKHASH` | d3d12_backend.cpp:7298 | 1 = serial 512-step bank hash instead of the 4-lane hash | env check passes (`1` skips it) | `1` |
| `MCLA_NO_CB_HOIST` | d3d12_backend.cpp:7511 | 1 = disable constant-buffer hoisting | env check fails (needs `1`) | `1` |
| `MCLA_NO_PASS_MEMO` | d3d12_backend.cpp:7817 | 1 = disable pass memo | env check fails (needs `1`) | `1` |
| `MCLA_NO_OCC_MAIN` | d3d12_backend.cpp:8240 | 1 = keep occlusion-bracketed draws on the main list | env check fails (needs `1`) | `1` |
| `MCLA_NO_VB_DEDUPE` | d3d12_backend.cpp:9126 | 1 = disable vertex-buffer dedupe | env check passes (`1` skips it) | `1` |
| `MCLA_NO_HW_ZPD` | d3d12_backend.cpp:11384 gpu_native_hooks.cpp:1733 render_thread.cpp:3292 | 1 = disable hardware z-pass discard | env check fails (needs `1`) | `1` |
| `MCLA_NO_OCCLUSION_QUERY` | d3d12_backend.cpp:11385 gpu_native_hooks.cpp:1734 render_thread.cpp:3291 | 1 = disable occlusion queries | env check fails (needs `1`) | `1` |
| `MCLA_NO_FENCE_LB` | d3d12_backend.cpp:13121 | 1 = disable the fence completed-value cache | env check passes (`1` skips it) | `1` |
| `MCLA_NO_ZPD` | gpu_cp.cpp:4748 | 1 = disable z-pass discard in CP | env check fails (needs `1`) | `1` |
| `MCLA_NO_NATIVE_CB` | gpu_native_hooks.cpp:353 | 1 = disable native command-buffer path | env check passes (`1` skips it) | `1` |
| `MCLA_NO_ELEM_MEMO` | gpu_native_hooks.cpp:626 | 1 = decode vertex elements every draw (no memo) | env check fails (needs `1`) | `1` |
| `MCLA_NO_IMM_STRIDE` | gpu_native_hooks.cpp:662 | 1 = immediate stream keeps template stride | env check fails (needs `1`) | `1` |
| `MCLA_NO_TEX_BLOCK` | gpu_native_hooks.cpp:860 | 1 = read the texture fetch block one dword at a time | env check fails (needs `1`) | `1` |
| `MCLA_NO_BANK_DEDUP` | gpu_native_hooks.cpp:975 render_thread.cpp:5521 | 1 = disable constant-bank dedupe by frame id | env check fails (needs `1`) | `1` |
| `MCLA_CMDBUF_CACHE` | gpu_native_hooks.cpp:1548 | 1 = enable the command-buffer cache (default OFF) | env check passes (`1` skips it) | `1` |
| `MCLA_NO_NATIVE_ZPD` | gpu_native_hooks.cpp:1737 | 1 = disable native ZPD (legacy path) | env check fails (needs `1`) | `1` |
| `MCLA_NO_FASTMEM` | guest_memory.cpp:97 | 1 = disable the fast guest-memory path | env check passes (`1` skips it) | `1` |
| `MCLA_NO_QUEUE_HYST` | render_queue.h:1131 | 1 = disable render-queue hysteresis (default ON) | env check passes (`1` skips it) | `1` |
| `MCLA_NO_QUEUE_STALL_LATCH` | render_queue.h:1135 | 1 = old queue stall latch | env check fails (needs `1`) | `1` |
| `MCLA_NO_QUEUE_RING` | render_queue.h:1159 | 1 = disable render-queue ring (default ON) | env check passes (`1` skips it) | `1` |
| `MCLA_QUEUE_BATCH_RELEASE` | render_thread.cpp, `RunTwoStage` | 1 = experimental retirement of up to eight ready draw or skip slots per queue lock | default off | `1` |
| `MCLA_PSO_HLSLHASH` | render_thread.cpp:284 | 0 = disable cached HLSL hash (default ON) | env check passes (`0` skips it) | `0` |
| `MCLA_PSO_REFCACHE` | render_thread.cpp:285 | 0 = disable translation-cache references (default ON) | env check passes (`0` skips it) | `0` |
| `MCLA_NO_ENV_MEMO` | render_thread.cpp:294 | 1 = disable environment memo (default ON) | env check passes (`1` skips it) | `1` |
| `MCLA_NO_PERSISTENT_GEO` | render_thread.cpp:3724 | 1 = disable persistent geometry | env check fails (needs `1`) | `1` |
| `MCLA_NO_MULTISTREAM` | render_thread.cpp:3728 | 1 = disable multistream vertex input | env check fails (needs `1`) | `1` |
| `MCLA_NO_CLEAR_FASTPATH` | render_thread.cpp:3732 | 1 = disable clear fast path | env check fails (needs `1`) | `1` |
| `MCLA_NO_PSO_DESERIALIZATION_FIX` | pipeline_cache.cpp:2083 | 1 = disable 4-byte RenderTargetWriteMask fix (restore corrupt=6084) | env check fails (needs `1`) | `1` |
| `MCLA_NO_PSO_DEPTH_BLEND_VALIDATION_FIX` | pipeline_cache.cpp:2394 | 1 = disable depth-only blend validation fix (restore corrupt=802) | env check fails (needs `1`) | `1` |
| `MCLA_NO_PSO_PREWARM_MT` | pipeline_cache.cpp:2617 | 1 = disable 4-thread parallel PSO prewarm (sequential fallback) | env check fails (needs `1`) | `1` |
| `MCLA_NO_PSO_PERSIST_DEDUP` | pipeline_cache.cpp:2748 | 1 = disable in-memory key deduplication before appending to pso_cache.bin | env check fails (needs `1`) | `1` |
| `MCLA_NO_DXIL_DISK_CACHE` | pipeline_cache.cpp:3391 | 1 = bypass loose build/dxil_cache/ files on disk (MCSC-only or compile) | env check fails (needs `1`) | `1` |
| `MCLA_NO_BMP_SKIP_BYPASS_FIX` | d3d12_backend.cpp:10279 | 1 = disable BmpSkip/IsBmpDumpDue check (restore redundant pre-skip GPU readbacks) | env check fails (needs `1`) | `1` |
| `MCLA_EMU_COST_PROBE` | gpu_cp.cpp:7386 xma_ffmpeg.cpp:76 | 1 = emit 2s [EMU-COST-PM4-MMIO] and [EMU-COST-XMA] microsecond telemetry | env check fails (needs `1`) | `1` |
| `MCLA_NO_XMA_DECODE` | xma_ffmpeg.cpp:150 | 1 = bypass FFmpeg XMA decode (silence stub for A/B benchmarking) | env check fails (needs `1`) | `1` |
| `MCLA_NO_READBACK_FORMAT_GUARD` | d3d12_backend.cpp:10341 | 1 = disable readback format/dim guard before CopyTextureRegion | env check fails (needs `1`) | `1` |
| `MCLA_NO_CMDLIST_RECOVER` | d3d12_backend.cpp:13434 | 1 = disable self-healing command list recreation in BeginFrame() | env check fails (needs `1`) | `1` |
| `MCLA_NO_SRV_RING_EXPAND` | d3d12_backend.cpp:1452 | 1 = revert dynamic 10,240-table SRV cursor to static 2,048-table slices | env check fails (needs `1`) | `1` |
| `MCLA_NO_FRAMEMEMO_INVALIDATE_FIX` | d3d12_backend.cpp:4512 | 1 = disable s_frameTextures invalidation & dimsFmtOk validation on pool slot reuse | env check fails (needs `1`) | `1` |
| `MCLA_NO_TEXSET_MEMO` | render_thread.cpp:3976 | 1 = disable texture-set memo | env check fails (needs `1`) | `1` |
| `MCLA_NO_TEXPLAN_MEMO` | render_thread.cpp:3976 render_thread.cpp:4181 | 1 = disable texture plan memo | env check fails (needs `1`) | `1` |
| `MCLA_TEXDESC_MEMO` | render_thread.cpp:4067 | texture descriptor memo switch (value read by code) | see site | see description |
| `MCLA_NO_LAYOUT_FASTHIT` | render_thread.cpp:6436 | 1 = disable the layout fast-hit path (default ON) | env check passes (`1` skips it) | `1` |
| `MCLA_NO_PSO_MEMO` | render_thread.cpp:8706 | 1 = disable thread-local PSO memo | env check passes (`1` skips it) | `1` |
| `MCLA_USE_PRECOMPILED_PSO` | render_thread.cpp:8760 | use precompiled PSO cache (value read by code) | see site | see description |
| `MCLA_NO_SPIN_PAUSE` | imports.cpp:7734 | 1 = no pause-spin before yielding the critical section | env check fails (needs `1`) | `1` |
| `MCLA_SHADER_CACHE` | dxc_runtime.cpp:179 | shader cache directory/switch | see site | see description |
| `MCLA_NO_DXIL_CACHE` | pipeline_cache.cpp:2307 | 1 = disable DXIL cache | env check fails (needs `1`) | `1` |
| `MCLA_NO_PSOCACHE` | pipeline_cache.cpp:3485 | 1 = disable PSO cache | env check fails (needs `1`) | `1` |

## Graphics fixes and shader pipeline (69)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_NO_LASTCOLOUR` | d3d12_backend.cpp:239 | 1 = disable the last-colour shortcut | env check fails (needs `1`) | `1` |
| `MCLA_FOLIAGE_BIND` | d3d12_backend.cpp:245 | 1 = foliage texture bind experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEXRACE_MAXAGE` | d3d12_backend.cpp:297 | max age in frames for the texture-race guard (unset = unlimited) | built-in value | number (see description) |
| `MCLA_NO_RBIND_P4` | d3d12_backend.cpp:4820 | 1 = disable render-target rebind priority 4 | env check fails (needs `1`) | `1` |
| `MCLA_NO_RESOLVED_SWZ` | d3d12_backend.cpp:4891 | 1 = identity swizzle for resolved textures | env check fails (needs `1`) | `1` |
| `MCLA_NO_DEPTH_RRRR` | d3d12_backend.cpp:4897 | 1 = depth resolves not bound with RRRR swizzle | env check fails (needs `1`) | `1` |
| `MCLA_DEPTH_SRV_CONST` | d3d12_backend.cpp:4909 d3d12_backend.cpp:4910 | experiment: depth SRV reads a constant 0 or 1 (optional hex base filter) | built-in value | number (see description) |
| `MCLA_DUMP_TEX_BASE` | d3d12_backend.cpp:5068 | dump texture at this guest base address | built-in value | number (see description) |
| `MCLA_DUMP_TEX_SLOT` | d3d12_backend.cpp:5073 | dump texture at this slot | built-in value | number (see description) |
| `MCLA_HALO_FIX` | d3d12_backend.cpp:5194 | halo/outline fix switch (value read by code) | env check fails (needs `1`) | `1` |
| `MCLA_ATLAS_TESTPAT` | d3d12_backend.cpp:5255 | 1 = atlas test pattern (debug) | see site | see description |
| `MCLA_FACE_TEX` | d3d12_backend.cpp:5585 | face texture switch (value read by code) | env check fails (needs `1`) | `1` |
| `MCLA_NO_TEXSET` | d3d12_backend.cpp:5622 | 1 = restore the single texture-set memo | env check fails (needs `1`) | `1` |
| `MCLA_NO_DSV` | d3d12_backend.cpp:8151 | 1 = disable depth-stencil view creation | env check fails (needs `1`) | `1` |
| `MCLA_NO_XUV_RS` | d3d12_backend.cpp:10363 shader_translator.cpp:343 | 1 = disable the XUV render-state path | env check fails (needs `1`) | `1` |
| `MCLA_NO_DEPTH_SUBRECT` | d3d12_backend.cpp:10477 | 1 = disable depth sub-rect handling | env check fails (needs `1`) | `1` |
| `MCLA_NO_CASCADE_ROW2` | d3d12_backend.cpp:10485 | 1 = old shadow-cascade row-2 matching | env check fails (needs `1`) | `1` |
| `MCLA_NO_SHADOW_DESTPOINT` | d3d12_backend.cpp:10501 | 1 = old shadow copy dest-point (offset added twice) | env check fails (needs `1`) | `1` |
| `MCLA_NO_STDZ_SHADOW_FIX` | render_thread.cpp:5225 render_thread.cpp:7468 d3d12_backend.cpp:7543 pipeline_cache.cpp:1290 | 1 = disable standard-Z shadow cascade fix (restore unconditional global depth mirroring) | env check fails (needs `1`) | `1` |
| `MCLA_NO_SAMPLER_HEAP_FIX` | d3d12_backend.cpp:5880 | 1 = disable multi-heap sampler ring and slot masking (restore 128-block overflow) | env check fails (needs `1`) | `1` |
| `MCLA_NO_MIP_MINLEVEL_FIX` | render_thread.cpp:4333 texture_decode.cpp:1613 d3d12_backend.cpp:5108 | 1 = disable mipMinLevel streaming fix (restore Null SRV fallback for poolVa=0) | env check fails (needs `1`) | `1` |
| `MCLA_NO_OCC_CLOSE_FIX` | d3d12_backend.cpp:11747 | 1 = disable auto-closing outstanding occlusion queries before command list Close() | env check fails (needs `1`) | `1` |
| `MCLA_DUMP_SHADERS` | pipeline_cache.cpp:3638 shader_translator.cpp:3270 | 1 = dump translated VS/PS pairs to build/shaders/ (default OFF) | env check fails (needs `1`) | `1` |
| `MCLA_OLD_DEPTH_RESOLVE` | d3d12_backend.cpp:10518 d3d12_backend.cpp:10518 | set = old depth-resolve path | see site | see description |
| `MCLA_STENCIL_TEX` | d3d12_backend.cpp:10645 | 1 = publish stencil as a texture (default OFF since 2026-11-24) **[added 2026-11-23/24]** | env check passes (`1` skips it) | `1` |
| `MCLA_NO_7E3_CLEAR` | d3d12_backend.cpp:10982 | 1 = disable the 7E3 clear | env check fails (needs `1`) | `1` |
| `MCLA_NO_RESOLVE_READBACK` | d3d12_backend.cpp:11058 | 1 = disable resolve readback | env check fails (needs `1`) | `1` |
| `MCLA_DEPTH_MIRROR` | d3d12_backend.h:44 | 0 = disable depth mirror (default ON) | env check passes (`0` skips it) | `0` |
| `MCLA_BLEND_PROBE` | gpu_cp.cpp:1202 | 0 = disable blend probe (default ON) | env check passes (`0` skips it) | `0` |
| `MCLA_TREE_PROBE` | gpu_device.cpp:30232 | 1 = tree descriptor probe (log-only) | env check fails (needs `1`) | `1` |
| `MCLA_TREE_DRAW` | gpu_device.cpp:30241 | 1 = tree draw descriptor log (log-only) | env check fails (needs `1`) | `1` |
| `MCLA_NO_VS_PATCH_KEEP` | gpu_native_hooks.cpp:495 | 1 = do not keep the patched VS loaded | env check fails (needs `1`) | `1` |
| `MCLA_NO_VS_RING_COPY` | gpu_native_hooks.cpp:503 | 1 = disable VS ring copy | env check fails (needs `1`) | `1` |
| `MCLA_NO_GUEST_CLEAR` | gpu_native_hooks.cpp:1235 | 1 = disable guest clear | env check fails (needs `1`) | `1` |
| `MCLA_NO_VS_LINK_COPY` | gpu_native_hooks.cpp:1834 | 1 = disable VS link copy | env check fails (needs `1`) | `1` |
| `MCLA_NO_OPAQUE_ALPHA1` | render_thread.cpp:1385 | 1 = do not force alpha to 1 on opaque draws | env check passes (`1` skips it) | `1` |
| `MCLA_CHARBLEND` | render_thread.cpp:1388 | 1 = log-only blend-state census for colour-writing draws | env check fails (needs `1`) | `1` |
| `MCLA_NO_CULLBOTH_SKIP` | render_thread.cpp:3701 | 1 = do not skip cull-both draws | env check fails (needs `1`) | `1` |
| `MCLA_NO_MRT` | render_thread.cpp:3736 | 1 = disable MRT | env check fails (needs `1`) | `1` |
| `MCLA_NO_YFLIP` | render_thread.cpp:3740 | 1 = disable Y flip | env check fails (needs `1`) | `1` |
| `MCLA_NO_ALPHA_TO_MASK` | render_thread.cpp:5570 render_thread.cpp:7406 render_thread.cpp:8450 | 1 = disable alpha-to-coverage clear handling | env check fails (needs `1`) | `1` |
| `MCLA_NO_STENCIL` | render_thread.cpp:5581 render_thread.cpp:7466 | 1 = disable stencil clear | env check fails (needs `1`) | `1` |
| `MCLA_DUMP_VS_HASH` | render_thread.cpp:8223 | dump VS by hash (debug) | built-in value | number (see description) |
| `MCLA_NO_RT7E3_CLAMP` | render_thread.cpp:8294 shader_translator.cpp:1866 | 1 = disable RT 7E3 clamp | env check fails (needs `1`) | `1` |
| `MCLA_NO_PARAM_GEN` | render_thread.cpp:8295 shader_translator.cpp:1014 | 1 = disable parameter generation | env check fails (needs `1`) | `1` |
| `MCLA_NO_RT7E3_BIAS` | render_thread.cpp:8304 | 1 = disable RT 7E3 colour exp-bias | env check fails (needs `1`) | `1` |
| `MCLA_ALPHA_JOIN` | render_thread.cpp:8463 | alpha join switch (value read by code) | env check fails (needs `1`) | `1` |
| `MCLA_UI_LIGHTS_GUARD` | wave3_guards.cpp:102 | 1 = UI lights guard | see site | see description |
| `MCLA_MAP_CURSOR_GUARD` | wave3_guards.cpp:113 | 1 = map cursor guard | see site | see description |
| `MCLA_TRAFFIC_BOUND_GUARD` | wave3_guards.cpp:123 wave3_guards.cpp:135 wave3_guards.cpp:145 (+1) | 1 = traffic bound guard | see site | see description |
| `MCLA_CAR_SHADER_GUARD` | wave3_guards.cpp:185 wave3_guards.cpp:198 | 1 = car shader guard | see site | see description |
| `MCLA_TREE_DRAWN` | wave3_guards.cpp:229 | 1 = tree-drawn log (log-only) | see site | see description |
| `MCLA_TREE_FIX` | wave3_guards.cpp:234 | 1 = dormant tree fix path (default OFF) | see site | see description |
| `MCLA_IMPOSTOR_GUARD` | wave3_guards.cpp:270 | 1 = impostor guard at known lr | see site | see description |
| `MCLA_IMPOSTOR_FORCE_SKIP` | wave3_guards.cpp:278 | 1 = force-skip impostors | see site | see description |
| `MCLA_TREE_GATE` | wave3_guards.cpp:289 | 1 = tree gate wrapper | see site | see description |
| `MCLA_TREE_GATE_FIX` | wave3_guards.cpp:290 | 1 = tree gate fix | see site | see description |
| `MCLA_NO_LOCKVIEW` | wave3_guards.cpp:792 | 1 = disable lock-view pool redirect | see site | see description |
| `MCLA_NO_CVIEW_MIRROR` | wave3_guards.cpp:845 | 1 = disable cview mirror | see site | see description |
| `MCLA_UI_REPEAT_FIX` | wave3_polish.cpp:105 wave3_polish.cpp:118 | 1 = UI repeat-rate fix | see site | see description |
| `MCLA_UI_30HZ_FIX` | wave3_polish.cpp:147 | 1 = UI 30 Hz fix | see site | see description |
| `MCLA_DXC_DIR` | dxc_runtime.cpp:408 dxc_runtime.cpp:409 | DXC runtime directory override | see site | see description |
| `MCLA_HLSL_PATCH` | dxc_runtime.cpp:590 | DEBUG: "find|replace" text substitution on HLSL before compile | see site | see description |
| `MCLA_DUMP_SHADER_HLSL` | dxc_runtime.cpp:695 | 1 = write missed HLSL for tools/shader_cache_build.py | see site | see description |
| `MCLA_FORCE_BLEND` | pipeline_cache.cpp:1462 | force blend state (value read by code) | env check fails (needs `1`) | `1` |
| `MCLA_BLEND_TEXT` | pipeline_cache.cpp:1525 | blend text switch (value read by code) | env check fails (needs `0`) | `0` |
| `MCLA_XUV_RS` | shader_translator.cpp:345 | 1 = XUV render-state path (shader translator) | see site | see description |
| `MCLA_NO_UCP` | shader_translator.cpp:1019 | 1 = disable user clip planes in VS | see site | see description |
| `MCLA_PS_NANSCRUB` | shader_translator.cpp:1853 | pixel-shader NaN scrub mode (integer) | built-in value | number (see description) |
| `MCLA_NO_RT_ALPHA_BIAS` | shader_translator.cpp:1872 | 1 = do not apply exp-bias to RT alpha | see site | see description |
| `MCLA_NO_VS_SAMPLER` | shader_translator.cpp:2670 | 1 = clamp VS samplers to 16 (no raise to 32) | env check fails (needs `1`) | `1` |
| `MCLA_OLD_VFETCH` | shader_translator.cpp:3020 | 1 = old integer vertex-fetch behaviour | env check fails (needs `1`) | `1` |
| `MCLA_TEXDEC_PROBE` | texture_decode.cpp:769 | texture decode probe (debug) | env check fails (needs `1`) | `1` |
| `MCLA_BC3_OLD` | texture_decode.cpp:850 | 1 = restore buggy BC1-tail behaviour (A/B) | env check passes (`1` skips it) | `1` |

## Debug, census and dumps (log-only unless noted) (64)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_NO_LEAN_CENSUS` | app.cpp:270 app.cpp:274 app.cpp:345 (+1) | 1 = per-draw census counters instead of lean shared counters | see site | see description |
| `MCLA_BOOT_CENSUS` | boot_host.cpp:1904 | log-only boot census of registrations and collision answers | see site | see description |
| `MCLA_WATCH_STREAM` | boot_host.cpp:3573 | 1 = watch guest stores to the stream instance (also needs MCLA_GUEST_WATCH=1) | see site | see description |
| `MCLA_PARK_SAMPLE` | boot_host.cpp:3856 | capture-only host RIP/stack sampler, 600 x 500 ms or until boot completes | see site | see description |
| `MCLA_PIXPROBE` | d3d12_backend.cpp:81 | 1 = enable the pixel probe readback (debug) | env check fails (needs `1`) | `1` |
| `MCLA_PIXPROBE_PASS` | d3d12_backend.cpp:87 | restrict the pixel probe to one pass | see site | see description |
| `MCLA_PIXPROBE_X` | d3d12_backend.cpp:96 | pixel probe X coordinate | built-in value | number (see description) |
| `MCLA_PIXPROBE_Y` | d3d12_backend.cpp:100 | pixel probe Y coordinate | built-in value | number (see description) |
| `MCLA_D3D12_DEBUG_LAYER` | d3d12_backend.cpp:1086 | D3D12 debug layer setting (read through GetEnvironmentVariableA) | see site | see description |
| `MCLA_BMP_EVERY` | d3d12_backend.cpp:7414 | write a BMP every N presents | built-in value | number (see description) |
| `MCLA_BMP_EVERY_MS` | d3d12_backend.cpp:7424 | write a BMP every N milliseconds | built-in value | number (see description) |
| `MCLA_BMP_MAX` | d3d12_backend.cpp:7444 | maximum number of BMP dumps | built-in value | number (see description) |
| `MCLA_DUMP_PS_BANK_PROG` | d3d12_backend.cpp:7612 d3d12_backend.cpp:7638 d3d12_backend.cpp:7697 | dump pixel-shader bank program (debug) | built-in value | number (see description) |
| `MCLA_DUMP_PS_BANK` | d3d12_backend.cpp:7632 d3d12_backend.cpp:7685 d3d12_backend.cpp:7701 | dump pixel-shader bank (debug) | env check fails (needs `1`) | `1` |
| `MCLA_BMP_DUMP` | d3d12_backend.cpp:10244 d3d12_backend.cpp:12455 | 1 = bypass the readback cap so late frames (movie, menus) are dumped | env check fails (needs `1`) | `1` |
| `MCLA_NO_BMP_READBACK_BOUND` | d3d12_backend.cpp:10248 | 1 = BMP readback cap unbounded (old behaviour) | env check fails (needs `1`) | `1` |
| `MCLA_PROBE_READBACK_BB` | d3d12_backend.cpp:10284 | backbuffer readback probe (debug) | env check fails (needs `1`) | `1` |
| `MCLA_SCENE_BMP` | d3d12_backend.cpp:10921 | scene BMP dump (radar/diag); read together with MCLA_LOG_LEVEL | env check fails (needs `1`) | `1` |
| `MCLA_BMP_SKIP` | d3d12_backend.cpp:12457 | start BMP dumps only after N presents | built-in value | number (see description) |
| `MCLA_PROBE_FLUSH_RED` | d3d12_backend.cpp:13878 | flush-probe red diagnostic | env check fails (needs `1`) | `1` |
| `MCLA_GUEST_PROFILE_START` | diag_threads.cpp:167 | delay in seconds before the guest-profile window opens | built-in value | number (see description) |
| `MCLA_GUEST_PROFILE_SECS` | diag_threads.cpp:167 | guest-profile window length in seconds, then final dump and stop | built-in value | number (see description) |
| `MCLA_GUEST_PROFILE` | diag_threads.cpp:279 | start the guest profiler thread | see site | see description |
| `MCLA_GUEST_PROFILE_TRACE` | diag_threads.cpp:160 | 1 = also write `guest_trace_<tid>.txt` (ms-of-day + stack index per sample) at the final dump; analyse with `tools/hitch_prof.py` | env check fails (needs `1`) | `1` |
| `MCLA_PM4_CENSUS` | gpu_cp.cpp:5226 | 1 = keep PM4 census rows (costs submit-thread time) | env check fails (needs `1`) | `1` |
| `MCLA_PURE_LO` | gpu_device.cpp:490 | low 32-bit mask of pure host-served ids (debug) | built-in value | number (see description) |
| `MCLA_PURE_HI` | gpu_device.cpp:491 | high 32-bit mask of pure host-served ids (debug) | built-in value | number (see description) |
| `MCLA_PURE_LIST` | gpu_device.cpp:492 | explicit list of pure host-served ids (debug) | built-in value | number (see description) |
| `MCLA_IOTRACE` | gpu_device.cpp:499 gpu_device.cpp:514 gpu_device.cpp:562 (+5) | 1 = I/O trace of the listed ids (census) | built-in value | number (see description) |
| `MCLA_TRACE_LIST` | gpu_device.cpp:499 | list of ids traced by MCLA_IOTRACE | built-in value | number (see description) |
| `MCLA_IOTRACE_DUMP` | gpu_device.cpp:532 | output path for IOTRACE dump | see site | see description |
| `MCLA_UNSKIP` | gpu_device.cpp:5114 | unskip a guest function (value read by code) | see site | see description |
| `MCLA_CAPTURE_DRAW` | gpu_device.cpp:5645 | capture a draw (debug) | env check fails (needs `1`) | `1` |
| `MCLA_FLOW_LOD` | gpu_device.cpp:7517 | 1 = flow LOD experiment | env check fails (needs `1`) | `1` |
| `MCLA_FENCE_HONOR` | gpu_device.cpp:7734 gpu_device.cpp:20340 | fence-honour switch (value read by code) | see site | see description |
| `MCLA_HONOR_DCBF` | gpu_device.cpp:17903 | honour dcbf cache-flush instructions | env check fails (needs `1`) | `1` |
| `MCLA_DCBF_CENSUS` | gpu_device.cpp:17907 | census of dcbf uses | env check fails (needs `1`) | `1` |
| `MCLA_FENCE_HONOR_CAP` | gpu_device.cpp:20344 | cap for fence honour (value read by code) | built-in value | number (see description) |
| `MCLA_FIXED_TOD` | gpu_device.cpp:21212 gpu_device.cpp:21216 | fixed time of day (determinism / repro) | see site | see description |
| `MCLA_FIXED_SEED` | gpu_device.cpp:21400 gpu_device.cpp:21404 | fixed random seed (determinism / repro) | built-in value | number (see description) |
| `MCLA_MOVIE_ALLOC_LOG` | gpu_device.cpp:22274 | log movie allocations | env check fails (needs `1`) | `1` |
| `MCLA_MOVIE_LOG` | gpu_device.cpp:22297 | 1 = movie log rows | env check fails (needs `1`) | `1` |
| `MCLA_LOD_LOAD` | gpu_device.cpp:30247 | 1 = LOD shading-group descriptor log (log-only) | env check fails (needs `1`) | `1` |
| `MCLA_GNH_DIAG` | gpu_native_hooks.cpp:76 | 1 = native GPU hook diagnostics | env check fails (needs `1`) | `1` |
| `MCLA_GUEST_WATCH` | guest_memory.cpp:226 guest_memory.cpp:278 | guest store watch (debug); pairs with MCLA_WATCH_STREAM | env check fails (needs `1`) | `1` |
| `MCLA_BCTR_CENSUS` | guest_memory.h:505 | 1 = census of bctr indirect branches | env check fails (needs `1`) | `1` |
| `MCLA_DUMP_CVARS` | main.cpp:15 | (no comment at site; read the code at the listed line) | see site | see description |
| `MCLA_CMDCOUNT` | render_thread.cpp:1262 | 1 = count non-draw commands (log-only census) | env check fails (needs `1`) | `1` |
| `MCLA_CHARPROBE` | render_thread.cpp:1391 | 1 = log-only probe naming skinned draws | env check fails (needs `1`) | `1` |
| `MCLA_VB_DUMP` | render_thread.cpp:4837 | dump vertex buffers (debug) | see site | see description |
| `MCLA_TONE_CENSUS` | render_thread.cpp:8414 | 1 = tone-map census | env check fails (needs `1`) | `1` |
| `MCLA_DUMP_PS_HASH` | render_thread.cpp:8415 pipeline_cache.cpp:2496 | hex program hash: dump that PS's translated HLSL once | built-in value | number (see description) |
| `MCLA_HASHVIZ_A0` | render_thread.cpp:8526 | hash visualisation alpha0 (debug) | env check fails (needs `1`) | `1` |
| `MCLA_TEXUSE` | render_thread.cpp:8573 | texture-use census (debug) | see site | see description |
| `MCLA_HASHVIZ` | render_thread.cpp:8617 | hash visualisation mode number (debug) | built-in value | number (see description) |
| `MCLA_VFS_TRACE` | vfs_rpf.cpp:47 | VFS trace switch (value read by code) | env check fails (needs `1`) | `1` |
| `MCLA_STREAM_ALLOC` | alloc_census.cpp:538 alloc_census.cpp:565 alloc_census.cpp:595 (+1) | 1 = stream allocation census (log-only) | env check fails (needs `1`) | `1` |
| `MCLA_WARP_TRACE` | stability_ports.cpp:145 | 1 = warp trace log | see site | see description |
| `MCLA_PROP_CENSUS` | wave3_guards.cpp:397 | 1 = near-prop draw census (log-only; added 2026-11-23) | see site | see description |
| `MCLA_PHYS_LIVE` | heap.cpp:1130 | 1 = live physical-allocation census (comment: ~33% of main thread) | env check fails (needs `1`) | `1` |
| `MCLA_TRACE_RESUME` | imports.cpp:10843 | set = trace resume (log) | env check fails (needs any value) | any value |
| `MCLA_HV_INTERP_HASH` | shader_translator.cpp:3321 | hash-viz interpolation hash (debug) | built-in value | number (see description) |
| `MCLA_HV_UV` | shader_translator.cpp:3326 | hash-viz UV (debug) | built-in value | number (see description) |
| `MCLA_HV_UV_IDX` | shader_translator.cpp:3330 | hash-viz UV index (debug) | built-in value | number (see description) |
| `MCLA_DUMP_IR_HASH` | shader_translator.cpp:3340 | dump shader IR by hash (debug) | built-in value | number (see description) |

## Guest kernel, memory, streaming and host stability (29)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_D3D12_INFOQUEUE` | d3d12_backend.cpp:1099 | D3D12 info-queue setting (read through GetEnvironmentVariableA) | see site | see description |
| `MCLA_PROTECT_DRAW_BUFFER` | d3d12_backend.cpp:13801 | protect draw buffer (value read by code) | env check fails (needs `0`) | `0` |
| `MCLA_CHAIN_FOLLOW` | gpu_cp.cpp:8361 | 1 = follow chained PM4 indirect buffers (opt-in) | env check passes (`1` skips it) | `1` |
| `MCLA_MEMSTREAM_NATIVE` | gpu_device.cpp:249 gpu_device.cpp:27467 gpu_device.cpp:29188 | native memory-stream implementation switch | env check passes (`0` skips it) | `0` |
| `MCLA_NO_HOST_SERVE` | gpu_device.cpp:486 task_dispatch_trace.cpp:43 task_dispatch_trace.cpp:376 | 1 = bypass host inflate/streamer/record-build interception | built-in value | number (see description) |
| `MCLA_DYN_ONLY` | gpu_device.cpp:708 | 1 = layout-independent job2 destinations (no hard-coded swfC root) | env check fails (needs `1`) | `1` |
| `MCLA_NO_FDFAIL_CLASS` | gpu_device.cpp:26061 | 1 = disable FD fail-class probe | env check fails (needs `1`) | `1` |
| `MCLA_NO_HOSTSERVE` | gpu_device.cpp:26258 | 1 = disable host serving of guest requests | env check passes (`0` skips it) | `0` |
| `MCLA_MEMDEV_NATIVE` | gpu_device.cpp:28190 | native memory-device path (comment: hangs at 16 s in mn2/mn3) | env check fails (needs `1`) | `1` |
| `MCLA_F930` | gpu_device.cpp:28947 gpu_device.cpp:29031 | F930 stream-object fix (default ON; 0 = off) | env check passes (`0` skips it) | `0` |
| `MCLA_NO_SHGRP_NULL_GUARD` | gpu_device.cpp:29931 | 1 = disable the shading-group null guard | env check fails (needs `1`) | `1` |
| `MCLA_NO_EXTRA_REGS` | gpu_native_hooks.cpp:832 | 1 = disable extra register handling | env check fails (needs `1`) | `1` |
| `MCLA_SKIP_PRIM8` | render_thread.cpp:3500 | skip primitive type 8 (value read by code) | see site | see description |
| `MCLA_RSC_HOSTFIX` | task_dispatch_trace.cpp:367 | 1 = RSC host fix | env check fails (needs `1`) | `1` |
| `MCLA_RSC_NATIVE_LOOKUP` | task_dispatch_trace.cpp:375 | 1 = native RSC lookup once the world pass has started | env check fails (needs `1`) | `1` |
| `MCLA_NO_VFS_LOCK_WAIT` | vfs_rpf.cpp:165 | 1 = disable VFS lock wait | env check fails (needs `1`) | `1` |
| `MCLA_EXPAND` | vfs_rpf.cpp:1569 | 1 = restore old behaviour (plain-text inflate fed to Z_DATA_ERROR) for A/B | env check passes (`1` skips it) | `1` |
| `MCLA_NO_STREAM_SKIP` | alloc_census.cpp:510 | 1 = disable stream skip | env check fails (needs `1`) | `1` |
| `MCLA_STREAM_DEFER_FIX` | alloc_census.cpp:512 | 1 = corrected sector deref (opt-in; comment says it deadlocks the title) | env check fails (needs `1`) | `1` |
| `MCLA_SECTOR_EVICT_FIX` | alloc_census.cpp:1078 | 0 = disable sector evict fix (default ON) | env check passes (`1` skips it) | `1` |
| `MCLA_NO_WARP_FIX` | stability_ports.cpp:144 | 1 = disable warp fix | see site | see description |
| `MCLA_NO_AI_GUARD` | stability_ports.cpp:555 | 1 = disable AI guard | see site | see description |
| `MCLA_NO_NATIVE_AES` | stability_ports.cpp:578 | 1 = disable native AES | see site | see description |
| `MCLA_NO_NATIVE_INFLATE` | stability_ports.cpp:670 | 1 = disable native inflate | see site | see description |
| `MCLA_NO_WAVE3_MENU` | wave3_menu.cpp:63 | 1 = disable wave3 in-game menu | see site | see description |
| `MCLA_T43_FORCE_INV_GATE` | heap.cpp:3624 | force invariant gate (experiment) | see site | see description |
| `MCLA_NO_XKDATA` | imports.cpp:8347 | 1 = disable XK data | env check fails (needs `1`) | `1` |
| `MCLA_NO_MINMAX_PREMUL` | pipeline_cache.cpp:1569 | 1 = disable min/max premultiply | env check fails (needs `1`) | `1` |
| `MCLA_PSO_NONGEOM_FALLBACK` | pipeline_cache.cpp:3682 | 1 = non-geometry PSO fallback (default WAIT since 2026-11-24) **[added 2026-11-23/24]** | env check passes (`1` skips it) | `1` |

## TEMP_ (test-only experiments; some are live defaults, see notes) (63)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `MCLA_TEMP_PERF_STAGES` | d3d12_backend.cpp:48 render_thread.cpp:278 | superseded alias of MCLA_PERF_STAGES (perf stage timing) | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_GUEST_SAMPLER` | d3d12_backend.cpp:3202 render_thread.cpp:3938 pipeline_cache.cpp:2553 (+1) | TEMP guest-sampler switch (guest samplers are default ON) | env check passes (`0` skips it) | `0` |
| `MCLA_TEMP_NO_FRAMEMEMO` | d3d12_backend.cpp:5026 | TEMP: 1 = disable the per-frame memo | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_NO_CBCACHE` | d3d12_backend.cpp:7347 d3d12_backend.cpp:7511 | TEMP: 1 = disable the constant-buffer cache | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_NO_EXPBIAS` | d3d12_backend.cpp:10772 | TEMP: 1 = skip resolve colour exp-bias (live default is ON) | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_NO_RESOLVE_MEMO_FLUSH` | d3d12_backend.cpp:10864 | TEMP: 1 = do not drop the descriptor memo on resolve | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_RESOLVE_RB` | d3d12_backend.cpp:10922 | TEMP: resolve readback diagnostic | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_PRESENT_BY_ACTIVITY` | d3d12_backend.cpp:13926 | TEMP: 2 = log, 1 = also present the busiest RT when the selected one is quiet | built-in value | number (see description) |
| `MCLA_TEMP_SAMPLER_ALL` | diag_threads.cpp:277 | TEMP: start the sampler thread | see site | see description |
| `MCLA_TEMP_GROWTH` | diag_threads.cpp:278 | TEMP: start the growth thread | see site | see description |
| `MCLA_TEMP_ZPD` | gpu_cp.cpp:4749 gpu_cp.cpp:6271 gpu_cp.cpp:6614 (+1) | TEMP: 1 = ZPD probe (ZPD itself is on by default) | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_NOSLEEPFIX` | gpu_device.cpp:7861 | TEMP: 1 = disable the guest pause-flag spin fix (fix is default ON) | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_CSTREAM` | gpu_device.cpp:20403 | TEMP: c-stream experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_CARS_BUDDY` | gpu_device.cpp:20564 alloc_census.cpp:743 | TEMP: cars buddy-allocator experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_REFUSE_WHY` | gpu_native_hooks.cpp:719 | TEMP: log why draws are refused | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_REPLAY_TAIL` | gpu_native_hooks.cpp:917 | TEMP: replay-tail experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_PRODUCER` | gpu_native_hooks.cpp:1163 | TEMP: producer experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_RAW_TSC` | guest_memory.cpp:1207 | TEMP: 1 = raw TSC timing experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_SAMPLER` | render_thread.cpp:998 | TEMP: sampler experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_FPS` | render_thread.cpp:1211 | TEMP: FPS probe | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_NO_UNTILE_WINDOW` | render_thread.cpp:3976 render_thread.cpp:4366 | TEMP: 1 = disable untile window | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_STRIDE36_UVDIV` | render_thread.cpp:4841 | TEMP: stride-36 UV divide experiment | see site | see description |
| `MCLA_TEMP_YFLIP_CENSUS` | render_thread.cpp:5225 | TEMP: Y-flip census | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_NO_NATIVEBANK_SKIP` | render_thread.cpp:5466 | TEMP: 1 = disable native bank skip (live default is ON) | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_DUMP_VSALL` | render_thread.cpp:6451 render_thread.cpp:7981 render_thread.cpp:8219 | TEMP: dump all VS | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_HUDDRAW` | render_thread.cpp:7715 | TEMP: HUD draw diagnostic (digit 0..9) | see site | see description |
| `MCLA_TEMP_SKYDRAW` | render_thread.cpp:9121 | TEMP: sky draw experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_DUMP_ALLDRAWS` | render_thread.cpp:9163 | TEMP: dump all draws | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_DUMP_CAP` | render_thread.cpp:9171 | TEMP: dump cap for alldraws | built-in value | number (see description) |
| `MCLA_TEMP_SECTOR_RADIUS` | alloc_census.cpp:570 | TEMP: float overriding the page-in radius (experiment) | built-in value | number (see description) |
| `MCLA_TEMP_BUDDY_CALLERS` | alloc_census.cpp:591 alloc_census.cpp:727 | TEMP: buddy allocator caller log | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_FREEGATE` | alloc_census.cpp:939 | TEMP: free-gate experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_RELCYCLE` | alloc_census.cpp:976 | TEMP: release-cycle experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_SIMMAP` | alloc_census.cpp:1141 | TEMP: car sim map census | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_CARS2_BIGPOOL` | alloc_census.cpp:1467 | TEMP: cars2 big-pool size in KiB | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_CARS2_BIGPOOL_FORCE` | alloc_census.cpp:1468 | TEMP: force cars2 big pool | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_BLENDSET` | alloc_census.cpp:1488 alloc_census.cpp:1514 alloc_census.cpp:1520 (+9) | TEMP: blend-set experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_ZSET` | alloc_census.cpp:1582 | TEMP: z-set experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_SUBSTEP` | alloc_census.cpp:1596 | TEMP: physics substep probe | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_WHEEL` | alloc_census.cpp:1614 | TEMP: wheel probe | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_GROUND` | alloc_census.cpp:1630 | TEMP: ground probe (read-only) | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_PROBE_MODE1` | alloc_census.cpp:1634 | TEMP: probe mode 1 | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_INTEG` | alloc_census.cpp:1690 | TEMP: integration probe | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_PROP_NO_VPCULL` | wave3_guards.cpp:397 | TEMP: 1 = disable viewport cull for props (added 2026-11-23) | see site | see description |
| `MCLA_TEMP_PROP_NO_OCCLUDE` | wave3_guards.cpp:398 | TEMP: 1 = disable prop occlusion (added 2026-11-23) | see site | see description |
| `MCLA_TEMP_PHYS_BYLR` | heap.cpp:3266 | TEMP: live physical bytes per caller, top 15 every 10 s | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_MEMSEM_DECOMMIT` | imports.cpp:6828 memory.cpp:1177 | TEMP: 0 = old decommit size (default ON; Xenia round-up) | env check passes (`0` skips it) | `0` |
| `MCLA_TEMP_MEMSEM_QSIZE` | imports.cpp:10730 | TEMP: 0 = old QuerySize (default ON; page-multiple size) | env check passes (`0` skips it) | `0` |
| `MCLA_TEMP_MEMSEM_POOL` | imports.cpp:12033 | TEMP: 0 = old pool ABI (default ON) | env check passes (`0` skips it) | `0` |
| `MCLA_TEMP_AUTOENTER` | xam.cpp:1209 | TEMP: auto-enter experiment (value read by code) | built-in value | number (see description) |
| `MCLA_TEMP_INPUT_ONLY` | xam.cpp:1232 | TEMP: input-only experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_HOLD_KEY` | xam.cpp (TempKeyDown) | TEMP: hold a named key; it goes through the normal keymap, so `W` = accelerate (docs/KEYMAP.md) | unset | key name (`W`, `Space`, `LShift`, ...) |
| `MCLA_TEMP_HOLD_KEY_AT` | xam.cpp:1356 | TEMP: hold key at a time (value read by code) | built-in value | number (see description) |
| `MCLA_TEMP_CMDFILE` | xam.cpp:1484 | TEMP: command file path | see site | see description |
| `MCLA_TEMP_HOLD_RT` | xam.cpp:1648 | TEMP: hold right trigger at time (seconds) | built-in value | number (see description) |
| `MCLA_TEMP_HOLD_LT` | xam.cpp:1649 | TEMP: hold left trigger at time (seconds) | built-in value | number (see description) |
| `MCLA_TEMP_DRIVE` | xam.cpp:1988 | TEMP: read-only drive-state log | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_DRIVE2` | xam.cpp:2009 | TEMP: read-only control-config log | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_VEH` | xam.cpp:2060 | TEMP: vehicle state log | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_VEHFIX` | xam.cpp:2061 | TEMP: vehicle fix experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_CARS2_VEH` | xam.cpp:2119 | TEMP: wheel drive chain experiment | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_FORCE_CULL_NONE` | pipeline_cache.cpp:1092 | TEMP: force cull-none | env check fails (needs `1`) | `1` |
| `MCLA_TEMP_FETCH_EPSILON` | shader_translator.cpp:327 | TEMP: fetch epsilon (value read by code) | see site | see description |

## lowercase (7)

| Switch | Where | What it does | When unset | Values that change it |
|---|---|---|---|---|
| `mcla_physics_continuous` | app.cpp:606 wave3_menu.cpp:226 wave3_menu.cpp:226 | (no comment at site; read the code at the listed line) | see site | see description |
| `cp_deferred_consume_experiment` | gpu_cp.cpp:2773 | lowercase env experiment in CP (deferred consume) | see site | see description |
| `cp_wait_regmem_ms` | gpu_cp.cpp:3802 | lowercase env: CP REGMEM wait bound in ms | built-in value | number (see description) |
| `cp_wait_regmem_nowriter_ms` | gpu_cp.cpp:3823 | lowercase env: CP REGMEM no-writer wait bound in ms | built-in value | number (see description) |
| `cp_ib_trace` | gpu_cp.cpp:6336 | lowercase env: trace CP indirect buffers | see site | see description |
| `mcla_phys_subpage` | heap.cpp:767 | lowercase env: physical sub-page experiment | see site | see description |
| `mcla_xtl_title_alloc` | imports.cpp:356 | lowercase env: title allocation experiment | env check passes (`0` skips it) | `0` |

## Notes on the TEMP_ group

Names with `TEMP` are described as test-only, but some control behaviour that is ON by default and only a `=0` (or `=1` for NO_) turns it off. Check the Unset column: `MCLA_TEMP_NO_EXPBIAS`, `MCLA_TEMP_NOSLEEPFIX`, `MCLA_TEMP_MEMSEM_DECOMMIT`, `MCLA_TEMP_MEMSEM_QSIZE`, `MCLA_TEMP_MEMSEM_POOL`, `MCLA_TEMP_ZPD`, `MCLA_TEMP_NO_NATIVEBANK_SKIP`, `MCLA_TEMP_GUEST_SAMPLER`, `MCLA_TEMP_PERF_STAGES`, `MCLA_TEMP_PRESENT_BY_ACTIVITY` are the ones that a plain 'test-only' reading would miss.

## In-game cvars (`MCLA_CVAR_*`, saved to `build/cache/mcla.toml`)

69 registrations. Type column is the macro used. Defaults are the registered default. `(next start)` / `(live toggle)` are as written in the description.

| Cvar | Type | Default | Category | Description | Registered at |
|---|---|---|---|---|---|
| `mcla_button_prompts` | STRING | `auto` | Controls | Button prompts: auto (Xbox fallback) | xbox | playstation | app.cpp:65 |
| `mcla_hide_cursor` | BOOL | `true` | Controls | Auto-hide the mouse cursor after idle / on gamepad input | app.cpp:40 |
| `mcla_intro` | STRING | `normal` | Controls | Intro: normal | skip (next start) | app.cpp:66 |
| `mcla_kb_control_style` | STRING | `stick` | Controls | Keyboard driving keys target the in-game control style: stick (Throttle_Stick) / trigger (Throttle_Trigger) | kernel/xam.cpp:1055 |
| `mcla_key_a` | STRING | `Return` | Controls | Keyboard: A (confirm) | kernel/xam.cpp:1071 |
| `mcla_key_b` | STRING | `Escape,Backspace` | Controls | Keyboard: B (cancel / back) | kernel/xam.cpp:1072 |
| `mcla_key_back` | STRING | `B` | Controls | Keyboard: BACK button | kernel/xam.cpp:1075 |
| `mcla_key_brake` | STRING | `S` | Controls | Keyboard: brake / reverse (stick style: right stick down; trigger style: LT) | kernel/xam.cpp:1057 |
| `mcla_key_cam_left` | STRING | `J` | Controls | Keyboard: camera left (stick style: LT; trigger style: right stick left) | kernel/xam.cpp:1064 |
| `mcla_key_cam_right` | STRING | `L` | Controls | Keyboard: camera right (stick style: RT; trigger style: right stick right) | kernel/xam.cpp:1065 |
| `mcla_key_cam_view` | STRING | `I` | Controls | Keyboard: change camera (stick style: Y; trigger style: RB) | kernel/xam.cpp:1063 |
| `mcla_key_dpad_down` | STRING | `Down` | Controls | Keyboard: DPAD down | kernel/xam.cpp:1068 |
| `mcla_key_dpad_left` | STRING | `Left` | Controls | Keyboard: DPAD left | kernel/xam.cpp:1069 |
| `mcla_key_dpad_right` | STRING | `Right` | Controls | Keyboard: DPAD right | kernel/xam.cpp:1070 |
| `mcla_key_dpad_up` | STRING | `Up` | Controls | Keyboard: DPAD up | kernel/xam.cpp:1067 |
| `mcla_key_handbrake` | STRING | `Space` | Controls | Keyboard: handbrake (stick style: RB; trigger style: A) | kernel/xam.cpp:1060 |
| `mcla_key_horn` | STRING | `H` | Controls | Keyboard: horn (trigger style: right stick click; stick style has no horn) | kernel/xam.cpp:1066 |
| `mcla_key_left_shoulder` | STRING | `Q` | Controls | Keyboard: LB | kernel/xam.cpp:1077 |
| `mcla_key_left_thumb` | STRING | `1` | Controls | Keyboard: left stick click | kernel/xam.cpp:1079 |
| `mcla_key_look_back` | STRING | `K` | Controls | Keyboard: look back (stick style: X; trigger style: right stick down) | kernel/xam.cpp:1062 |
| `mcla_key_lt` | STRING | `U` | Controls | Keyboard: raw left trigger | kernel/xam.cpp:1081 |
| `mcla_key_nitro` | STRING | `LShift` | Controls | Keyboard: nitro (stick style: right stick click; trigger style: X) | kernel/xam.cpp:1061 |
| `mcla_key_right_shoulder` | STRING | `E` | Controls | Keyboard: RB | kernel/xam.cpp:1078 |
| `mcla_key_right_thumb` | STRING | `2` | Controls | Keyboard: right stick click | kernel/xam.cpp:1080 |
| `mcla_key_rt` | STRING | `O` | Controls | Keyboard: raw right trigger | kernel/xam.cpp:1082 |
| `mcla_key_rx_left` | STRING | `Numpad4` | Controls | Keyboard: raw right stick left | kernel/xam.cpp:1085 |
| `mcla_key_rx_right` | STRING | `Numpad6` | Controls | Keyboard: raw right stick right | kernel/xam.cpp:1086 |
| `mcla_key_ry_down` | STRING | `Numpad2` | Controls | Keyboard: raw right stick down | kernel/xam.cpp:1084 |
| `mcla_key_ry_up` | STRING | `Numpad8` | Controls | Keyboard: raw right stick up | kernel/xam.cpp:1083 |
| `mcla_key_start` | STRING | `Tab,P` | Controls | Keyboard: START (pause) | kernel/xam.cpp:1076 |
| `mcla_key_steer_left` | STRING | `A` | Controls | Keyboard: steer left (left stick X) | kernel/xam.cpp:1058 |
| `mcla_key_steer_right` | STRING | `D` | Controls | Keyboard: steer right (left stick X) | kernel/xam.cpp:1059 |
| `mcla_key_throttle` | STRING | `W` | Controls | Keyboard: accelerate (stick style: right stick up; trigger style: RT) | kernel/xam.cpp:1056 |
| `mcla_key_x` | STRING | `C` | Controls | Keyboard: X button | kernel/xam.cpp:1073 |
| `mcla_key_y` | STRING | `V` | Controls | Keyboard: Y button | kernel/xam.cpp:1074 |
| `mcla_keymap_log` | BOOL | `false` | Controls | Log the resolved keyboard map whenever it changes | kernel/xam.cpp:1087 |
| `mcla_left_stick_deadzone` | FLOAT | `24.0f` | Controls | Left stick dead zone (percent of full travel, 0..30) | kernel/xam.cpp:851 |
| `mcla_right_stick_deadzone` | FLOAT | `24.0f` | Controls | Right stick dead zone (percent of full travel, 0..30) | kernel/xam.cpp:852 |
| `mcla_vibration` | BOOL | `true` | Controls | Controller vibration (rumble) | kernel/xam.cpp:853 |
| `display_mode` | STRING | `windowed` | Display | Window mode: windowed | fullscreen | borderless | borderless_fullscreen | app.cpp:60 |
| `fullscreen` | BOOL | `false` | Display | Fullscreen window (live toggle) | app.cpp:61 |
| `mcla_ambient_occlusion` | BOOL | `true` | Display | Ambient occlusion (game dev switch noao when off) | app.cpp:52 |
| `mcla_aspect_ratio` | STRING | `auto` | Display | Guest picture aspect: auto (16:9), 16:9, 43:18 | d3d12_backend.cpp:271 |
| `mcla_depth_of_field` | BOOL | `true` | Display | Depth of field (live toggle) | app.cpp:59 |
| `mcla_display_gamma` | STRING | `tv` | Display | Display gamma: tv (BT.709, type 2) or pc (sRGB, type 1) | kernel/imports.cpp:9018 |
| `mcla_fast_car_shadows` | BOOL | `false` | Display | Fast (cheaper) car shadows | app.cpp:49 |
| `mcla_foliage_impostors` | BOOL | `true` | Display | Foliage impostors for distant trees | app.cpp:50 |
| `mcla_fullscreen_blur` | BOOL | `true` | Display | Fullscreen blur post effect | app.cpp:51 |
| `mcla_lod_scale` | FLOAT | `1.0f` | Display | Guest LOD distance scale (next start) | app.cpp:64 |
| `mcla_motion_blur` | BOOL | `true` | Display | Motion blur (live toggle) | gpu_device.cpp:52 |
| `mcla_race_shadows` | BOOL | `true` | Display | Dynamic race shadows (game dev switch noraceshadows when off) | app.cpp:48 |
| `mcla_shadows` | BOOL | `true` | Display | Guest shadows (game dev switch noshadows when off) | app.cpp:53 |
| `resolution_scale` | INT | `1` | Display | Internal render scale 1..3 (next start) | app.cpp:63 |
| `vsync` | BOOL | `false` | Display | D3D12 present vsync (live toggle) | app.cpp:62 |
| `mcla_checkpoint_sweep` | BOOL | `true` | MCLA | Swept segment continuation for checkpoints and trigger lines | hooks/frame_timing_ports.cpp:94 |
| `mcla_dt_max` | FLOAT | `0.125f` | MCLA | Maximum frame delta clamp in seconds | hooks/frame_timing_ports.cpp:72 |
| `mcla_float_clock` | BOOL | `true` | MCLA | Double-precision shadow accumulators for engine timer +0x14/+0x18 | hooks/frame_timing_ports.cpp:74 |
| `mcla_fps` | INT | `60` | MCLA | Target FPS (-1 = stock 30 Hz timing, 0 = uncapped, 1..240 = FPS cap) | hooks/frame_timing_ports.cpp:70 |
| `mcla_pace_at_swap` | BOOL | `true` | MCLA | Hold frames to target FPS at swap boundary instead of before timer update | hooks/frame_timing_ports.cpp:78 |
| `mcla_physics_continuous` | BOOL | `true` | MCLA | Continuous-time scaling for camera boom, chassis filter, bike gyro, race clock | hooks/frame_timing_ports.cpp:80 |
| `mcla_poll_spin_us` | INT | `40` | MCLA | Microseconds to spin before sleeping in mcla_poll_wait | hooks/frame_timing_ports.cpp:84 |
| `mcla_poll_tail_us` | INT | `400` | MCLA | Microseconds before deadline to wake and spin in mcla_poll_wait | hooks/frame_timing_ports.cpp:86 |
| `mcla_poll_wait` | BOOL | `true` | MCLA | Sleep on release event + HR timer instead of Sleep(0) spin in sub_82148A10 | hooks/frame_timing_ports.cpp:82 |
| `mcla_pump_sleep_max_ms` | INT | `-1` | MCLA | Optional cap (ms) for sub_82144888 sleep (-1 = use wake-on-demand / stock) | hooks/frame_timing_ports.cpp:90 |
| `mcla_pump_wake_on_demand` | BOOL | `true` | MCLA | Wake sub_82144888 pump thread on demand when main thread waits on ring | hooks/frame_timing_ports.cpp:88 |
| `mcla_pump_wake_pause_s` | INT | `60` | MCLA | Seconds to pause pump wake-on-demand after first audio underrun | hooks/frame_timing_ports.cpp:92 |
| `mcla_script_pad_latch_ms` | INT | `100` | MCLA | Milliseconds to latch missed button edges for polling script threads (0 = off) | hooks/frame_timing_ports.cpp:96 |
| `mcla_swap_unlock` | BOOL | `true` | MCLA | Unlock swap interval 2 -> 1 in sub_824199B0 when FPS unlock is active | hooks/frame_timing_ports.cpp:76 |
| `tu83_manual_spawn` | BOOL | `false` | MCLA Kernel | Enable manual TU83 worker spawn (EXPERIMENTAL - workaround for missing async trigger, defaults OFF) | patches.cpp:369 |
| `mcla_patch_groups` | STRING | `all` | MCLA Renderer | Which hook groups to install: all|none|sdk,guest,native | patches.cpp:367 |
| `mcla_lean_census` | BOOL | `true` | Performance | Lean shared census counters (next start) | app.cpp:68 |
| `mcla_lean_copy` | BOOL | `true` | Performance | Lean per-draw copy path (next start) | app.cpp:69 |
| `mcla_render_2stage` | BOOL | `true` | Performance | Two-stage render pipeline (next start) | app.cpp:67 |
| `mcla_profile_name` | STRING | `SWA` | Profile | Synthetic local profile name (startup only) | app.cpp:58 |
| `mcla_d3d12_msaa_line_guard` | INT | `-1` | Renderer | AMD MSAA line guard: -1=auto (AMD 0x1002), 0=off, 1=force | d3d12_backend.cpp:265 |
| `renderer_mode` | STRING | `native` | Renderer | Renderer mode: legacy | native | capture | renderer_mode.cpp:8 |
| `mcla_settings_menu` | BOOL | `true` | UI | In-game PC settings menu | app.cpp:45 |

Note: `mcla_hide_cursor`, `mcla_settings_menu`, etc. are cvars, not env switches; they are not repeated in the env tables.

## 2026-11-28 — hardware emulation removal (default ON, KEEP = rollback)

| Env | Default | Effect | Source |
|---|---|---|---|
| `MCLA_KEEP_MMIO_EMULATION=1` | OFF | Restore the legacy register shadow and fixed reads beyond the native vblank status. The ring doorbell remains available. | `gpu_cp.cpp` |
| `MCLA_KEEP_CP_EMULATION=1` | OFF (emulation removed) | Restore PM4 IB recursion, WAIT_REG_MEM spins, doorbell/vblank `DrainRing` | `gpu_cp.cpp:49,2343,3539,5403,5512` |
| `MCLA_KEEP_X_SPLIT=1` | OFF (X-split fix active) | Restore Y-only `isSplitTile` test | `d3d12_backend.cpp:10416-10417` |
| `MCLA_TEX_IMP_DIAG=1` | OFF | Log `TEX-IMP-DIAG` payload hashes (first 500 + every 100th) | `d3d12_backend.cpp` |
| `MCLA_TEXBIND_DIAG=1` | OFF | Log `TEXBIND-DIAG` contentId / cache-hit / base | `d3d12_backend.cpp` |

Texture-cache budget cvars: `mcla_texture_cache_soft_mb` (3072) / `mcla_texture_cache_hard_mb` (3584), env `MCLA_TEXTURE_CACHE_SOFT_MB` / `MCLA_TEXTURE_CACHE_HARD_MB`, launcher graphics presets LOW=1024/1280, MEDIUM=2048/2560, HIGH=3072/3584 (`app.cpp:56,237,335`, `config/settings_schema.json`).

## CMake build options for guest code (2026-12-01, `docs/evidence/RECOMP_OVERHEAD_AUDIT.md` §7)

Configure-time (`cmake -D...=... build`); each one rebuilds all 176 guest TUs.

| Option | Default | Effect | Measured |
|---|---|---|---|
| `MCLA_GUEST_NO_EH` | OFF | guest TUs get `/EHa-s-c-` (no C++/async EH; unwind tables kept) | no consistent win (§7a) |
| `MCLA_BCTR_OUTLINE` | OFF | `bctrl` census path outlined into `census::CensusIndirectCall`, hot path marked likely | no win (§7b) |
| `MCLA_GUEST_DIRECT_CALLS` | OFF | overlay `--direct`: direct calls to functions no `src/` file names go to `__imp__sub_X`; startup exits with `DIRECT-CALL-STALE` (rc 3) if one is overridden after configure | no consistent win (§7c) |
| `MCLA_GUEST_INLINE_THRESHOLD` | empty (225) | `-mllvm -inline-threshold=N` on guest TUs | 1000 tested with direct calls, no win (§7c) |

## 2026-12-01 — render queue, audio wait, PSO map (`docs/evidence/SUBMIT_OFFLOAD.md`, `docs/evidence/AUDIO_FIX.md`, `docs/evidence/STREAMING_HITCHES.md` §8)

| Switch | Default | Effect |
|---|---|---|
| `MCLA_NO_PREP_EARLY_PUBLISH=1` | off (early publish on) | 2-stage prep publishes a segment only after all its draws are prepared; default publishes first and the record thread waits per draw slot. Not the committed (`4cf6342`) one-command-at-a-time ring: batching (64) and the prep workers stay on, so an A/B on this switch measures early publish only on top of batching |
| `MCLA_RESOLVE_BARRIER` | on (resolve is a barrier) | `0` = `RESOLVE_GUEST` is not a prep barrier; tested on top of early publish, no consistent win, stays opt-in |
| `MCLA_KWFSO_AUDIO_UNCAPPED=0` | off (exemption on) | the guest mixer request event `0x828CD9AC` is capped by `MCLA_KWFSO_MAX_MS` again (audio dies) |
| `MCLA_PSO_CACHE_MAX=<n>` | 16384 | in-memory PSO map size; `4096` = old cap that evicted the prewarm |
| `MCLA_VINYL_PSO_PACK=<path>` | uses `pso_vinyl_pack.bin` beside the executable if present | Optional compatible cache pack for vinyl baking. The title and user caches take priority. |
| `MCLA_NO_VINYL_PSO_PACK=1` | pack lookup enabled | Skips the optional vinyl pack. |
| `MCLA_NO_PSO_REFUSAL_SHORTCIRCUIT=1` | skip cold requests after a confirmed DXC load failure | Restores the old queue behavior for diagnosis. Cache hits and explicit debug fallback modes keep their existing behavior. |
| `MCLA_NO_PCORE=1` | off (mode 1 on) | no CPU-set / QoS / MMCSS change for the hot threads (`docs/evidence/PCORE_SCHEDULING.md`) |
| `MCLA_PCORE_MODE=<mask>` | 1 | hot threads (`guest-821C91C8`, `render`, `render-prep`, `render-w*`): bit 1 = `SetThreadSelectedCpuSets` to the highest `EfficiencyClass` (no-op on non-hybrid CPUs), bit 2 = EcoQoS off (thread + process), bit 4 = MMCSS "Games" (rejected: worst tails) |
| `MCLA_NO_HR_PACE=1` | off (high-resolution pace on) | frame limiter waits on `CreateWaitableTimerExW(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)` instead of `std::this_thread::sleep_for`; `1` restores the legacy path for A/B (`PACE-LATE hrTimer=0`) |
| `MCLA_RSC_PLACE_GATE=0` | on | the host W31/W32 place re-dispatch runs even when the rebase table is empty and `obj+24 != 0` (the guaranteed F-1001 fatal); default skips it with `RSC-PLACE-NOCTX` |
| `MCLA_P0_BLACK_PROBE=1` | off | per-present `P0-BF` line for suspect guest-RT presents (no world composite, >1 BeginFrame, wipe after draw, refused/degenerate composite quad); `MCLA_P0_BLACK_PROBE_ALL=1` prints every present |
| `MCLA_NO_MOD_EARLY=1` | off (early lookup on) | texture mods: skip the override cache lookup before CPU expand (old path: every bind of an overridden contentId texture re-expands on the render thread, ~1 FPS with 61 overrides) |
| `MCLA_NO_MOD_ROOTS=1` | off | texture mods/dumps ignore `game_data_root` / `cache_root` and use `<exe>/game_data/mods`, `<exe>/cache/texture_dump` (old) |
| `MCLA_NO_FRAMEMEMO_INVALIDATE_FIX=1` | off | (existing) also skips the new mod-dims allowance: a resized override is accepted by the frame memo when the resident matches the recorded override size |
| `MCLA_CARLIGHT_TRACE=1\|2` | off | log-only: `CARLIGHT-DRAW/STATE` for additive and MIN/MAX guest-RT draws, level 2 = every guest-RT draw for frames `MCLA_CARLIGHT_FROM` .. `+MCLA_CARLIGHT_FRAMES` (default 0, 8); `CARLIGHT-FRAME` per-frame counts |

## 2026-12-01 evening — PC settings, widescreen front-end, auto-enter, 2-stage ordering (`docs/evidence/PC_SETTINGS.md`, `docs/evidence/WIDESCREEN.md` §7, `docs/evidence/SUBMIT_OFFLOAD.md` §9)

| Switch / cvar | Default | Effect |
|---|---|---|
| `mcla_quality_preset` / `MCLA_QUALITY_PRESET` | `custom` | `low`/`medium`/`high`/`ultra` write scale, motion blur, DOF, AO, shadows, race/fast-car shadows, LOD, aniso (table in `docs/evidence/PC_SETTINGS.md`); env applies it at start |
| `mcla_anisotropic_filter` / `MCLA_ANISOTROPIC_FILTER` | 0 | 2/4/8/16 = anisotropic filtering forced on trilinear guest samplers (and raised on aniso ones); live, `ANISO:` log line |
| `mcla_widescreen` / `MCLA_WIDESCREEN=1\|0` | `auto` | Hor+ in gameplay when the window is not 16:9; non-gameplay frames pillarboxed; live |
| `mcla_widescreen_hud` / `MCLA_WIDESCREEN_HUD=0` | true | swf HUD squeezed into a centred 16:9 area; live |
| `MCLA_DEPTH_OF_FIELD=0\|1` | unset | start-time override of `mcla_depth_of_field` |
| `MCLA_WIDESCREEN_SHELL=0` | off | keep Hor+ on non-gameplay frames (old front-end) |
| `MCLA_WIDESCREEN_PROBE=1` | off | `FE-PROBE t=` per-second swf census (ctx, stage, count, `hud=`, `k=`) |
| `MCLA_TEMP_AUTOENTER` | unset | (changed) never presses START once a gameplay HUD movie has been drawn (`GAMEPLAY-HUD`, `AUTOENTER: gameplay HUD seen, START suppressed`); A is still pressed |
| `MCLA_TEMP_CMDFILE` | unset | (extended) `SET <cvar>=<value>` sets a cvar live (`TEMP-CMDFILE set ... ok=`); word buffer 95 bytes |
| `MCLA_PREP_WORKERS=<n>` | 2 | 2-stage prep worker threads (was undocumented) |
| `MCLA_2STAGE_ALL_BARRIER=1\|2` | 0 | 1 = every command is a prep barrier, 2 = CLEAR_GUEST and PRESENT too (diagnostic) |
| (behaviour) 2-stage prep at PRESENT | on | the prep thread ends a segment at each guest PRESENT and waits for that present's write-watch harvest before preparing the next frame's draws (restores the pre-batching order) |
| `MCLA_NO_PREP_PRESENT_HARVEST=1` | off | 2-stage prep does not wait for the PRESENT's write-watch harvest before preparing the next frame (the ordering bug, `docs/evidence/SUBMIT_OFFLOAD.md` §7) |
| `MCLA_NO_BCTR_NULLSLOT_GUARD=1` | off (guard on) | indirect calls to an empty function-table slot execute at 0 again instead of `BCTR-NULLSLOT` + skip (`docs/evidence/BIKE_CRASH.md`) |
| CMake `MCLA_RECOMP_DIR` | `generated/ppc_xenon` | recompiled TU directory; the bike-crash build uses `build/xr_hybrid/ppc_xenon` |

## 2026-12-01 late — switch codegen, car lights, vinyls, vblank (`docs/evidence/BIKE_CRASH.md` §6, `docs/evidence/CAR_LIGHTS.md`, `docs/evidence/VINYLS.md`)

| Switch / cvar | Default | Effect |
|---|---|---|
| (build) `tools/emit_dropped_ops.py` `SWITCH_U64` | on | every generated `switch (rN.u64)` compiled as `switch (rN.u32)` (531 sites, census-checked); fixes the `lr=82239EE0` crash |
| `MCLA_ALPHA_JOIN=1` | off | (extended) masks printed per RT (`mmrgb=`/`mma=`/`minrgb=`/`mina=`), plus `MINMAX-MRT` for draws exporting to an RT the MIN/MAX premultiply does not cover |
| `MCLA_NO_MINMAX_CONST_OK=1` | off | constant blend factors on a MIN/MAX equation drop the draw again (`PC-BLEND-CONSTANT`), old behaviour |
| (behaviour) MIN/MAX source-factor premultiply | per RT | `XE_MM_RGB_MASK` / `XE_MM_A_MASK` / `XE_MIN_RGB_MASK` / `XE_MIN_A_MASK` bit n = `oCn`; `MCLA_NO_MINMAX_PREMUL=1`, `MCLA_NO_MIN_PREMUL=1` unchanged |
| `MCLA_VINYL_READBACK=1` | (superseded 12-02 later: default on, `=0` turns it off) | read back the 512x512 fmt-6 livery bake (+ mips at base+1 MB..+0x157FFF) into guest memory and make the guest thread wait for it (`RESOLVE-READBACK`, `VINYL-RB-SYNC`); off because the bake itself is still empty |
| `MCLA_VBLANK_HZ=<30..480>` | unset = 59.94 Hz (16.683 ms) | guest vblank interrupt rate (`VBLANK-RATE period_ns=` logged once) |
| `MCLA_TEMP_INPUT_ONLY=1` | off | (documented) ignore real keyboard and pads; harness inputs (`MCLA_TEMP_AUTOENTER`, `MCLA_TEMP_CMDFILE`, hold keys) still apply. Use for every test run on the owner's machine |

## 2026-12-02 — pause-menu PC rows, stale mip chain, game-thread host costs (`docs/evidence/PC_SETTINGS.md` §7, `docs/evidence/VINYLS.md`)

| Switch / cvar | Default | Effect |
|---|---|---|
| `mcla_settings_menu` / `MCLA_NO_WAVE3_MENU=1` | on | (changed) pause -> SETTINGS tab gets DISPLAY / PERFORMANCE / CONTROLS submenus built from the game's own menu states and row classes; off = no states created, hooks pass through |
| `MCLA_MENU_SAVE_PATH=<file>` | unset = `cache/mcla.toml` | where the in-game menu saves the contract keys when a submenu is left (tests point it at a scratch copy) |
| `MCLA_TEMP_CMDFILE` | unset | (extended) a pad word may carry a hold time: `DOWN 80` = hold 80 ms (default 250 ms auto-repeats ~3 list rows) |
| `MCLA_NO_STALE_MIP_FIX=1` | off (fix on) | a resolve into a level of a resolved-mip chain whose size/format changed is refused again (`mip-barrier-failed`) instead of marking the level unfilled (`RESOLVED-MIPS-STALE`) |
| `MCLA_TEMP_VINYL_TRACE=1` | off | log only: `VINYL-DRAW` / `-RASTER` / `-TRACE` / `-RBGATE` / `-STATS` / `-REFUSE` / `-USE` for the livery bake |
| `MCLA_PKT_CAP_BULK=1` | off | PKT-CAP `CaptureWindow` reads the push window with one `ReadBytes` + byte swap instead of word by word (3 pinned pairs: +0.7 FPS mean, won 2/3, not consistent, so opt-in) |
| `MCLA_TEXBIND_SETS=<64..4096, pow2>` | 512 | texture-bind memo slots (direct-mapped); 4096 + `MCLA_CB_TABLE_SLOTS=2048` lost 2 of 3 pinned pairs, stays default |
| `MCLA_CB_TABLE_SLOTS=<16..2048, pow2>` | 256 | constant-bank table slots per frame |
| (behaviour) `MCLA_UI_LIGHTS_GUARD`, `MCLA_NO_FPS_UNLOCK`, `MCLA_FPS_LIMIT`, `MCLA_MOTION_BLUR` | — | read once per process instead of per call (values unchanged; `MCLA_MOTION_BLUR` is cleared into the cvar at boot anyway) |

## 2026-12-02 (later) — vinyl readback default on, menu close/keyboard/scale (`docs/evidence/VINYLS.md`, `docs/evidence/PC_SETTINGS.md` §8)

| Switch | Default | Meaning |
|---|---|---|
| `MCLA_VINYL_READBACK=0` | on (was opt-in `=1`) | turn off the livery readback (512/1024 fmt-6 bake + mips into guest memory). The guest thread no longer waits per resolve; the compression thread (`sub_8236F4F8` hook) waits until all issued readbacks landed (`VINYL-COMPRESS ... waited_us=`) |
| `MCLA_TEMP_VINYL_TRACE=1` | off | (extended) `VINYL-COMPRESS` per compression: player, layer count, source/dest texture, non-zero words before/after; dumps the first 12 untiled sources to `build/vinyl_src_NN_WxH.raw`; `VINYL-USE dest=1` + `VINYL-USE-TEX` for draws sampling a compressed vinyl |
| (log) `VINYL-RB-COST` | info | render-thread cost of each vinyl readback (copy + fence + tile + write), first 4 and every 100th, with running total |
| `MCLA_TEMP_CMDFILE` | unset | (extended) `KEY <name> [ms]` holds a keyboard key (names as in `mcla_key_*`, e.g. `Down`, `Return`, `Escape`, `Tab`) on both keyboard paths (key->pad map and keystroke queue); default hold 120 ms |
| (behaviour) `resolution_scale` save | — | if `MCLA_RENDER_SCALE` / `--scale` overrode the toml at start and the value is unchanged, the menu save and the shutdown save leave `resolution_scale` out (the toml keeps the configured value) |
