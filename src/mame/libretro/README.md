# libretro driver

GroovyMAME can run libretro cores as an emulated system named `libretro`.
The core runs one `retro_run` per emulated frame, so switchres, frame delay
and vsync apply to it like to any other system. Both software rendered and
OpenGL hardware rendered cores are supported.

Tested on Linux only so far.

## Building

The driver is part of a regular build. For a quick build containing only
this driver and the emulator core (SDL2 OSD):

```
make SOURCES=src/mame/libretro/libretro.cpp SUBTARGET=gmlibretro -j$(nproc)
```

This produces `./gmlibretro`. It needs the usual GroovyMAME SDL2 build
dependencies (SDL2, SDL2_ttf, fontconfig, X11/Xrandr, libdrm development
packages).

## Options

| Option | Default | Purpose |
|---|---|---|
| `-L`, `-libretro_core` | | The core: a full path, a file name, or a core name (`genesis_plus_gx`, the platform suffix `_libretro.so`/`.dll`/`.dylib` is added), the last two searched in `libretropath` |
| `-libretropath` | `libretro` | Search path for the cores (several directories separated by `;`) |
| `-cart`, `-cartridge` | | The content (ROM, GDI, CHD...), with the extensions the core accepts |
| `-libretro_system_directory` | `libretro/system` | System directory given to the core: BIOS files, some cores also write there |
| `-libretro_gl_device` | default GPU | GPU rendering hardware rendered cores, as a DRM render node, e.g. `/dev/dri/renderD129` (Linux only) |
| `-libretro_gl_readback` | `auto` | Readback of hardware rendered frames: `persistent`, `pbo` or `direct`, to compare them |

`-verbose` logs the core, its geometry and timing, the GPU used and the
readback timings of hardware rendered cores.

## Files

| What | Where |
|---|---|
| Core options (Tab menu, **Core Options**) | `<cfg_directory>/libretro/<core name>.opt`, RetroArch format (`key = "value"`), written when changed |
| Core options, older location, read first | `<libretro_system_directory>/<core name>.opt` |
| Battery save RAM | `<nvram_directory>/libretro/<content name>.srm` |
| Save directory given to the core | `<nvram_directory>/libretro/` |

`<core name>` is the name the core reports, e.g. `Genesis Plus GX`, like
RetroArch's per-core `.opt` files, which can be copied as is.

## Running

Software rendered core:

```
gmlibretro libretro -L genesis_plus_gx -cart "Sonic The Hedgehog 2 (World).md"
```

Hardware rendered core:

```
gmlibretro libretro -L flycast -cart "Game (Europe).gdi"
```

Cores are looked up in `libretropath` (`libretro/` by default); add
`-libretropath /path/to/cores` or give the full path to `-L`.

## Input mapping

The RetroPads are MAME inputs named after MAME's buttons, followed by
what the core calls them for the loaded game: `P1 Button 1: A`. The
buttons are numbered by rows, like a six button cabinet: the bottom row
of the RetroPad (Y B A) is Button 1 to 3, the top row (L X R) Button 4
to 6, then L2 R2 L3 R3 are Button 7 to 10.

What is set in **Input (this system)** belongs to the core and is saved
in `cfg/libretro/<core name>.cfg`, next to its options; **Input
(general)** stays the mapping shared by all cores and MAME systems. So
each core can have its own button order (the NES only uses B and A,
CPS games in FBNeo put punches on Y X L...).

The device plugged in each port (light gun, multitap, mouse, keyboard...)
is chosen in **Core Options > Controllers**, from the list of the core,
like the Device Type of RetroArch, and saved in the same file. Choosing a
keyboard restarts the core on `libretro_kbd`.

Light guns use MAME's light gun inputs (Lightgun X/Y of each player): a
real gun, or the mouse with `-lightgun_device mouse`. The trigger is
Button 1 and reload Button 2, like MAME gun games, then Button 3 to 5 are
the auxiliary buttons. The crosshair is the core's own (an option of most
cores), MAME doesn't draw one.

## Keyboard

Computer cores (Amiga, C64, CPC...) need a full keyboard. It is on the
`libretro_kbd` system, a clone of `libretro`: there MAME starts with the
UI controls disabled, so all keys go to the core, and Scroll Lock toggles
them back (Tab menu, F-keys). The natural keyboard and paste work too.

A core that reads keys (VICE, PUAE) restarts as `libretro_kbd` by itself.
A core that only takes keyboard events doesn't: libretro can't tell a
computer core from a console core with an optional keyboard (Flycast
registers the same callback for the Dreamcast keyboard). For those
computer cores (Caprice32), start `libretro_kbd` directly:

```
gmlibretro libretro_kbd -L cap32 -cart "Game.dsk"
```

The RetroPads keep their default keys: on `libretro_kbd` a key mapped to
both acts on both, as with MAME computers that have joysticks. Play with
a gamepad, type on the keyboard.

## BIOS files

BIOS files go in the system directory (`libretro/system/` by default), in
the layout each core expects: see the core's page on docs.libretro.com, or
the `firmwareN_path` lines of its `.info` file. For instance Flycast wants
`libretro/system/dc/dc_boot.bin` (and `dc_flash.bin`, `naomi.zip`,
`awbios.zip`... for NAOMI and Atomiswave), and writes its VMU files there,
so the system directory must be writable.

## Hardware rendering

OpenGL cores (compatibility, core profile, OpenGL ES 2/3) get an OpenGL
context owned by the driver: on Linux it's created with EGL on a DRM render
node, so it works under X11, Wayland and the KMS console; on Windows with
WGL on a hidden window. The frame is read back into a
bitmap within the same frame (no added frame of latency), so hardware
rendered cores work with every video backend, including `kmsraw` and
MiSTer. On Linux, the GPU rendering the core can differ from the one
driving the display (`-libretro_gl_device`); on Windows the default GPU is
used.

Not supported yet: Vulkan and Direct3D cores, hardware rendering on
macOS.

## Notes

- Switchres has no Wayland backend: for CRT mode switching, run fullscreen
  under X11 or on the KMS console. Use `-window` for tests on a Wayland
  desktop.
- `-noreadconfig` ignores `mame.ini`, handy to test in isolation.
