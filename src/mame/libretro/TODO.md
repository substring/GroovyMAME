# libretro driver - TODO

Priorities: P1 first, P3 last.

## P1

- **Multi-disc content (.m3u)**: cores parse the `.m3u` themselves; the
  driver has to implement the disk control interface
  (`RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE` / `_EXT_INTERFACE`: eject,
  set index, add image, labels), add a disc control menu, and keep the
  selected disc across save states.
- **Rotation and aspect ratio**: `RETRO_ENVIRONMENT_SET_ROTATION` (needed by
  FBNeo vertical games) and the aspect ratio reported by the core (the
  screen is fixed at 4:3 today).
- **Per-game input configuration**, on top of the per-core one
  (`cfg/libretro/<core name>.cfg`).
- **Refresh rate changes don't reach switchres** (Calamity fixes it in the
  next GroovyMAME version): a new refresh rate with the same size never switches the mode
  on Linux. The SDL OSD only calls `check_resolution_change` when the
  minimum size changes (`sdl_window_info::update`, a condition inherited
  from MAME, where only the size matters), while the Windows OSD checks
  every frame. It affects any GroovyMAME driver changing its refresh rate
  alone; cores do it often (Flycast: 60, 59.945 then 59.827 Hz at the same
  size). Reproduced with the test core (`TESTENV_FPS=1`) against the fake
  MiSTer server. Fix: also compare the primary screen frame period there
  (about 5 lines in `src/osd/sdl/window.cpp` and `window.h`).
- **Hardware rendering**
  - Validate on Windows (WGL context, `d3d11` and `opengl` renderers): builds
    with MinGW, never run yet.
  - Vulkan cores (`vkCmdCopyImageToBuffer` into cached host memory, read
    back in the same frame).
  - macOS.

## P2

- **Reuse RetroArch per-core and per-game configuration**: mirror
  RetroArch's layout under `cfg/libretro/<core name>/` so its `config/<core
  name>/` folders can be copied as is: `<core>.opt`, `<content dir>.opt`,
  `<game>.opt` (priority game > directory > core), `*.switchres.ini`
  overrides (native switchres format), and the CRT keys of the `.cfg`
  overrides (`crt_switch_resolution` -> monitor, `crt_switch_resolution_super`
  -> super_width, `crt_switch_porch_adjust` -> h_size = 1 + porch / 100,
  `crt_switch_center_adjust` -> h_shift, `crt_switch_vertical_adjust` ->
  v_shift). The current `cfg/libretro/<core name>.opt` moves to
  `cfg/libretro/<core name>/<core name>.opt`. Validate with real RetroArch
  files, then document.
- **Downscale high internal resolutions to native (SSAA)** for CRT: cores
  render upscaled through their own options (Flycast, Beetle PSX,
  PCSX-ReARMed) and the screen follows the upscaled size. Downscale on the
  GPU before the readback for hardware rendered cores (also less to read
  back), by block averaging for software cores; setting per core in a
  "GroovyMAME" category of the Core Options menu. Also needed for MiSTer,
  whose renderer is limited to 768x576.
- **Mode switches at startup**: the display switches mode three times when
  starting (default 320x240, then the base geometry reported by the core,
  then the size of the first frame; Sonic 2: 320x240, 256x192, 320x224).
  Wait for the real geometry before reconfiguring the screen.
- **Speed below 100% with cores running two frames per `retro_run`**:
  Flycast games rendering at 30 fps (Demolish Fist) run at 95-97%, in a
  window as well as to MiSTer, while Virtua Tennis 2 and Genesis Plus GX
  reach 99.7-100%. Each run emulates two frames within one frame slot, and
  the next slot skips `retro_run`; check whether the heavy frames overrun.
- **Controller inputs**: the device of each port is chosen in Core Options
  > Controllers, light guns are read from MAME's light gun inputs; still
  missing are mice, the right analog stick, and rumble. Validate the gun
  aim with a real game (edges, letterboxing).
- **Audio**: integrate with GroovyMAME's audio synchronization instead of
  the simple queue, validate on a CRT.
- **Rewind**: check that MAME's `-rewind` works with the core states.

## P3

- **Expose the core memory as MAME address spaces**
  (`retro_get_memory_data`, `RETRO_ENVIRONMENT_SET_MEMORY_MAPS`) through a
  device with `device_memory_interface`: debugger memory viewer and
  watchpoints, Lua access, base for cheats and RetroAchievements. The
  debugger can't step into the core's CPUs; debug cores with gdb.
- Core cheats (`retro_cheat_set`: Game Genie, Action Replay codes).
- RetroAchievements.
- Subsystems (`retro_load_game_special`: Super Game Boy, Sufami Turbo...).
- Study RetroArch's netplay. Goes with a real `RETRO_ENVIRONMENT_GET_USERNAME`
  answer (it returns no name today): the player name comes from a new option
  in `mame.ini`.
  To stay compatible with RetroArch, refuse
  `RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK` during a netplay session as
  RetroArch does (the core then runs without it on every peer), so netplay
  must be known before the core is loaded.

## Not prioritized

- Validate fullscreen on a CRT with switchres and frame delay.
- Automated test of the 16 buttons of the 4 RetroPads.
- Window title still "libretro core [libretro]" (built by the OSD before the
  core is loaded).
- **TAS (tool-assisted speedrun) use**: frame advance, save states, Lua and
  `-record`/`-playback` already work. Missing: rerecording (load a state
  while recording and go on from there; MAME's `.inp` can't, so a movie
  format of the driver, ideally RetroArch's `.bsv`: start state + input per
  `retro_run`), the core memory for RAM search/watch (see P3), lag frame
  counter (no `input_poll` during a `retro_run`), the frame pacing state in
  save states for strict determinism, and `SET_SERIALIZATION_QUIRKS` to warn
  about non deterministic cores.

## Deliberately ignored for now

- **Run-ahead** (emulating frames ahead and rolling back through the core
  states to hide the game's internal input lag): it changes the original
  behavior of the game, costs 2 to 3 times the emulation per frame, and
  needs cores fully deterministic in their states. GroovyMAME's frame delay
  already reduces the latency without changing the game.

## Out of scope

Jobs for an external frontend: downloading and updating cores, playlists
with thumbnails, BIOS checks from `.info` files. Niche libretro interfaces:
microphone, camera, sensors, location, MIDI.

## Done

- Software rendered cores: video, audio, 4 RetroPads, MAME save states,
  battery save RAM.
- Command line: `-L` (path, file name or core name in `libretropath`),
  `-cart`.
- Core Options menu, options saved per core (RetroArch format).
- OpenGL hardware rendered cores on Linux (EGL) and Windows (WGL), read back
  in the same frame, working with every video backend.
- Content in zip and 7z archives.
- Input menu shows the core's button names for the loaded game
  (`SET_INPUT_DESCRIPTORS`): "P1 Button 1: A".
- Input mapping per core: Input (this system) is saved in
  `cfg/libretro/<core name>.cfg`.
- Full keyboard on `libretro_kbd` (polled keys and keyboard events); cores
  that read keys move to it, event-only computer cores (Caprice32) are
  started on it by hand (see README).
- Small environment calls: `GET_INPUT_MAX_USERS` (as many RetroPads as MAME
  has players), `GET_INPUT_DEVICE_CAPABILITIES`, `GET_JIT_CAPABLE`,
  `SET_VARIABLE`, `GET_USERNAME` (no name yet, see netplay).
- Frame pacing on the emulated time for cores running more than one frame
  per `retro_run`.
- Checked with MiSTer output (`-video mister`) against a fake GroovyMiSTer
  server.
- Minimal footprint in MAME: new files, plus small additions to
  `mame.lst`, `emuopts`, `mainmenu.cpp`, `info.cpp` and `frontend.lua`.
