# DSF Linux

Play **Driver: San Francisco** (PC, v1.04) on Linux with **DSFRemaster**, an enhancement mod for the
original game:

- native-resolution output with **AMD FSR 1** or Catmull-Rom upscaling and RCAS sharpening
- **FXAA** on the 3D scene, with the HUD, menus and text drawn at full output resolution
- **Large Address Aware** patch (4 GB instead of 2 GB)
- 16x anisotropic filtering, triple buffering and intro-logo skip
- shader dump and override tools for modders

The game runs through **Wine** (or Proton) with **DXVK** translating Direct3D 9 to Vulkan. You need
your own copy of the game, because this project ships no game files.

## Requirements

- Linux x86-64 and the PC version of the game (1.04).
- **Wine 10.1+**, or [umu-launcher](https://github.com/Open-Wine-Components/umu-launcher) to use Proton.
  Some distributions still ship Wine 10.0. If yours does, use the
  [WineHQ packages](https://gitlab.winehq.org/wine/wine/-/wikis/Download) or umu.
- A GPU driver with **Vulkan 1.4** for DXVK: Mesa 25.1+ (Intel, AMD) or NVIDIA 550+. Without one,
  the game falls back to WineD3D (OpenGL).
- `python3`, `curl` (or `wget`), `tar`. Optional: `winetricks`, `vulkan-tools`, `gamemode`.

Ubuntu / Debian:

```sh
sudo dpkg --add-architecture i386 && sudo apt update
sudo apt install wine wine32:i386 winetricks vulkan-tools mesa-vulkan-drivers mesa-vulkan-drivers:i386 python3 curl
```

Fedora: `sudo dnf install wine winetricks vulkan-tools python3 curl`
Arch (with `multilib`): `sudo pacman -S wine winetricks vulkan-tools lib32-vulkan-intel python curl`
(`lib32-vulkan-radeon` on AMD).

## Install

1. Download `dsf-linux-<version>.tar.gz` from [Releases](../../releases) and unpack it.
2. Point the installer at your game folder (the one with `Driver.exe`):

   ```sh
   ./install.sh --game-dir "/path/to/Driver San Francisco"
   ```

The installer:

- puts DSFRemaster into the game folder (`scripts/DSFRemaster.asi`), and downloads the
  [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) 10.0.5 as `dinput8.dll` if it is
  missing
- sets the Large Address Aware flag in `Driver.exe`, keeping a backup as `Driver.exe.orig`
- creates a Wine prefix in `~/.local/share/dsf-linux-wine/prefix`
- installs [DXVK](https://github.com/doitsujin/dxvk) 3.1.1 there, so the game folder stays usable from Windows
- installs `d3dcompiler_47` with winetricks, plus the `dsf-linux` launcher and an app-menu entry

Every download is checked against a pinned SHA-256. Run `./install.sh --help` for options:
`--runner umu`, `--no-dxvk`, `--prefix`, and offline DXVK.

If you play the same folder on Windows too (for example from a mounted NTFS drive), nothing changes
there. Your saves and `graphics.ini` are in `Documents/Ubisoft/Driver San Francisco`, which Wine maps
to `~/Documents`.

## Play

```sh
dsf-linux             # DXVK when Vulkan 1.4 is available, otherwise WineD3D
dsf-linux --wined3d   # force OpenGL
dsf-linux --hud       # FPS / frame-time overlay
dsf-linux --winecfg   # Wine settings (controllers, audio)
```

Settings are in `~/.config/dsf-linux-wine/config` and `scripts/DSFRemaster.ini`. Logs are in
`~/.local/state/dsf-linux-wine/last-run.log` and `scripts/DSFRemaster.log`.

Under Wine, DSFRemaster reads one extra section:

```ini
[Linux]
DisplayMode=borderless   ; used instead of [Display] Mode=auto; exclusive mode switches are unreliable under Wine
SdlControllers=0         ; Wine already exposes PlayStation / Switch / generic pads as XInput
```

**Steam:** add `Driver.exe` as a non-Steam game, select a Proton version, and set the launch options to
`WINEDLLOVERRIDES="dinput8=n,b" %command%`.

## Native engine (preview)

The release also carries a preview of a native Linux engine: our own code, which reads your game's
files from the game folder at run time, the way OpenMW does for Morrowind. It needs no Wine and
changes nothing in the game folder. You drive any of the game's cars through San Francisco, with the
game's own shaders, lighting, sky, sun shadows, post-processing, damage and chase camera, and the
DSFRemaster output stage (FXAA, FSR 1 / Catmull-Rom, RCAS) with your `DSFRemaster.ini`. The city has
the game's traffic and pedestrians, the driving HUD with its minimap, the game's main and pause menus,
car and city sounds, the soundtrack and the driver's speech, and you can Shift into other cars.
`--missions` starts the story's first mission; the rest of the story and the cutscenes are not there
yet.

```sh
./install.sh --native --game-dir "/path/to/Driver San Francisco"
dsf-native                       # drive (F11 full screen, Esc pause menu)
dsf-native --front-end           # start at the game's main menu
dsf-native --missions            # the story's first mission
dsf-native --list-cars           # the cars in the game's vehicle pack
dsf-native --car "Cop Car 01"    # another car
dsf-native --help                # keys and options
```

It needs an x86-64 Linux with glibc 2.38 and GCC 13's libstdc++ or newer (Ubuntu 24.04, Fedora 39,
current Arch) and an OpenGL 3.3 driver (tested on Intel UHD 620 through WSL 2). Under WSL 2 the launcher uses Mesa's D3D12 driver and WSLg's Wayland. Settings:
`~/.config/dsf-linux-native/config`. Remove it with `./uninstall.sh --native`.

## Troubleshooting

| Problem | Fix |
| --- | --- |
| Black screen or crash at start | `dsf-linux --wined3d`. If that works, check `vulkaninfo --summary` for Vulkan 1.4. |
| `Shader compile ... failed` in DSFRemaster.log | `WINEPREFIX=~/.local/share/dsf-linux-wine/prefix winetricks -q d3dcompiler_47` |
| Controller not seen | Check it under `dsf-linux --winecfg` → Game Controllers. If it is missing there, set `SdlControllers=1`. |
| Game folder not writable | The NTFS drive is read-only: turn off Windows Fast Startup, then remount. |

## Uninstall

Run `./uninstall.sh`, or `./uninstall.sh --purge-prefix` to delete the Wine prefix as well. The game
folder is left as it is, since everything in it also works on Windows.

## Building DSFRemaster

```sh
sh dsfremaster/build.sh          # needs llvm-mingw (i686-w64-mingw32-clang) on PATH
sh scripts/make-release.sh       # plugin + dist/dsf-linux-<version>.tar.gz
```

Before it changes any engine setting, the plugin checks the game version against FNV-1a hashes of the
engine functions it calls (`src/engine_sigs.h`, made with `tools/gen_sigs.py` from an original
`Driver.exe`). Only those hashes are stored, never game code.

Releases are built and published by GitHub Actions (`.github/workflows/release.yml`): push a `v*` tag, or press **Run workflow** in the Actions tab to publish `v<linux/files/VERSION>`.
The native engine is built outside this repository. A release that carries it gets
`dsf-native-<version>-linux-x86_64.tar.gz` uploaded before the workflow runs, and the workflow packs it into the
tarball as `native/`. A `.github/release-notes/v<version>.prerelease` file makes the release a pre-release.

## Layout

```
linux/         installer, launcher (dsf-linux), uninstaller, DXVK config
native/        (release tarball only) the native engine preview: dsf-native launcher, bin/, lib/
dsfremaster/   the D3D9 enhancement plugin (C, llvm-mingw), its default ini and tools
scripts/       release packaging
```

## Notes

Driver: San Francisco is a trademark of Ubisoft. This project is not affiliated with or endorsed
by Ubisoft and contains none of its files. Third-party code credits are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
