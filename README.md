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
sh dsfremaster/build.sh /path/to/original/Driver.exe   # needs llvm-mingw (i686-w64-mingw32-clang) on PATH
sh scripts/make-release.sh /path/to/original/Driver.exe
```

Releases are built by GitHub Actions when a `v*` tag is pushed (`.github/workflows/release.yml`). The
workflow takes the engine signatures from the `DSF_ENGINE_SIGS_B64` repository secret
(`base64 -w0 dsfremaster/src/engine_sigs.h`).

The first build generates `src/engine_sigs.h` from your own unmodified `Driver.exe`. The plugin uses
these byte signatures to check the game version before it changes engine settings. The header contains
bytes from the game, so it is not stored in this repository.

## Layout

```
linux/         installer, launcher (dsf-linux), uninstaller, DXVK config
dsfremaster/   the D3D9 enhancement plugin (C, llvm-mingw), its default ini and tools
scripts/       release packaging
```

## Notes

Driver: San Francisco is a trademark of Ubisoft. This project is not affiliated with or endorsed
by Ubisoft and contains none of its files. Third-party code credits are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
