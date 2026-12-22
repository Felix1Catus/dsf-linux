#!/usr/bin/env bash
# DSF Linux (Wine) installer: sets up Driver: San Francisco + DSFRemaster to run on Linux
# through Wine (or Proton via umu-launcher) with DXVK.
#
#   ./install.sh --game-dir "/path/to/Driver San Francisco"
#
# What it touches:
#   game folder : scripts/DSFRemaster.asi (+ .ini [Linux] section), dinput8.dll / SDL3.dll if missing,
#                 Large Address Aware flag in Driver.exe (backup kept as Driver.exe.orig).
#                 All of these also work when the same folder is used from Windows.
#   your home   : Wine prefix, config, launcher (~/.local/bin/dsf-linux), menu entry.
#
#   ./install.sh --native --game-dir "/path/to/Driver San Francisco"
#
# installs the native engine instead (preview): our own Linux engine that reads the game's files
# from the game folder at run time. It changes nothing in the game folder and needs no Wine.
#   your home   : ~/.local/share/dsf-linux-native, config, launcher (~/.local/bin/dsf-native), menu entry.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP=dsf-linux-wine
DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
CONFIG_HOME="${XDG_CONFIG_HOME:-$HOME/.config}"
BIN_DIR="${DSF_BIN_DIR:-$HOME/.local/bin}"

DXVK_VERSION=3.1.1
DXVK_URL="https://github.com/doitsujin/dxvk/releases/download/v${DXVK_VERSION}/dxvk-${DXVK_VERSION}.tar.gz"
DXVK_TAR_SHA256=40565b4a724aadc4433fa4e010b4b23916d9b1f1baeee64e17186db94f54e608
DXVK_D3D9_X32_SHA256=265888c31ca78dffa290c39cb7e50bfb02762590e41927906e46fb32f01497fa
UAL_DINPUT8_SHA256=fb4424b1927e447c64d097bd78db0ce5805ae1e4b28307cabdb92a037edcbefa
UAL_URL="https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases/download/v10.0.5/Ultimate-ASI-Loader.zip"
UAL_ZIP_SHA256=39afa5fbbff65976d0243ca706408bddddc3967c5370cfec3fb3937b079106f2

GAME_DIR=""
PREFIX="$DATA_HOME/$APP/prefix"
RUNNER=wine
WITH_DXVK=1
WITH_D3DCOMPILER=1
DXVK_TARBALL=""
NATIVE=0
NATIVE_FROM=""

usage() {
  cat <<EOF
Usage: $0 --game-dir DIR [options]

  --game-dir DIR       Driver: San Francisco folder (the one with Driver.exe)
  --prefix DIR         Wine prefix to create/use (default: $PREFIX)
  --runner wine|umu    wine = system Wine 10.1+ with DXVK installed into the prefix (default)
                       umu  = Proton through umu-launcher (Proton brings its own DXVK)
  --no-dxvk            don't install DXVK (render with WineD3D/OpenGL instead)
  --no-d3dcompiler     don't install Microsoft d3dcompiler_47 with winetricks
  --dxvk-tarball FILE  use an already downloaded dxvk-${DXVK_VERSION}.tar.gz (offline install)
  --native             install the native engine (preview) instead: no Wine, nothing in the game folder
  --native-from DIR    the native engine's folder (default: native/ next to this script)
  -h, --help           this help
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --game-dir) GAME_DIR="${2:?}"; shift 2 ;;
    --prefix) PREFIX="${2:?}"; shift 2 ;;
    --runner) RUNNER="${2:?}"; shift 2 ;;
    --no-dxvk) WITH_DXVK=0; shift ;;
    --no-d3dcompiler) WITH_D3DCOMPILER=0; shift ;;
    --dxvk-tarball) DXVK_TARBALL="${2:?}"; shift 2 ;;
    --native) NATIVE=1; shift ;;
    --native-from) NATIVE_FROM="${2:?}"; NATIVE=1; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

say()  { printf '\033[1;34m==>\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33mwarning:\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[1;31merror:\033[0m %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }
sha256_of() { sha256sum "$1" | cut -d' ' -f1; }

# ---------------------------------------------------------------- game folder
if [ -z "$GAME_DIR" ] && [ -f "$HERE/../Driver.exe" ]; then GAME_DIR="$HERE/.."; fi
[ -n "$GAME_DIR" ] || { usage >&2; die "--game-dir is required"; }
GAME_DIR="$(cd "$GAME_DIR" && pwd)" || die "game folder not found"
for f in Driver.exe DFEngine.dll binkw32.dll; do
  [ -f "$GAME_DIR/$f" ] || die "$GAME_DIR does not look like Driver: San Francisco ($f missing)"
done
# ---------------------------------------------------------------- native engine (--native)
# A file of the game folder by its path inside it, in any letter case.
find_ci() {
  local at="$1" part found
  local -a parts
  IFS=/ read -ra parts <<<"$2"
  for part in "${parts[@]}"; do
    found="$(find "$at" -mindepth 1 -maxdepth 1 -iname "$part" -print -quit 2>/dev/null)"
    [ -n "$found" ] || return 1
    at="$found"
  done
  printf '%s\n' "$at"
}
if [ "$NATIVE" = 1 ]; then
  NAPP=dsf-linux-native
  SRC="${NATIVE_FROM:-$HERE/native}"
  [ -x "$SRC/bin/dsf-drive" ] && [ -f "$SRC/lib/libSDL3.so.0" ] && [ -x "$SRC/dsf-native" ] \
    || die "no native engine in $SRC (the release tarball has it in native/)"
  [ "$(uname -m)" = x86_64 ] || die "the native engine is built for x86-64 Linux"
  for f in Install/dngvehicles.sp Install/san_francisco.dngc media/SfxMisc.fchunk; do
    find_ci "$GAME_DIR" "$f" >/dev/null || die "$GAME_DIR has no $f (the native engine reads the PC game's files, version 1.04)"
  done
  say "Installing the native engine $(cat "$SRC/VERSION" 2>/dev/null || true) (preview)"
  DEST="$DATA_HOME/$NAPP"
  mkdir -p "$DATA_HOME" "$BIN_DIR" "$CONFIG_HOME/$NAPP" "$DATA_HOME/applications"
  # copy next to the old install first, then swap, so a failed copy leaves the old one working
  NEW="$(mktemp -d "$DATA_HOME/.$NAPP.XXXXXX")"
  cp -R "$SRC/." "$NEW/"
  chmod 0755 "$NEW" "$NEW/dsf-native" "$NEW/bin/dsf-drive"
  if [ -e "$DEST" ]; then mv "$DEST" "$NEW.old"; fi
  mv "$NEW" "$DEST"
  rm -rf "$NEW.old"
  ln -sfn "$DEST/dsf-native" "$BIN_DIR/dsf-native"
  if have ldd && grep -q "not found" <<<"$(ldd "$DEST/bin/dsf-drive" 2>&1)"; then
    warn "the engine is missing libraries on this system:"
    ldd "$DEST/bin/dsf-drive" 2>&1 | grep "not found" >&2 || true
  fi
  NCFG="$CONFIG_HOME/$NAPP/config"
  if [ -f "$NCFG" ]; then
    # keep the player's other settings, point at this game folder
    grep -v '^GAME_DIR=' "$NCFG" > "$NCFG.new" || true
    printf 'GAME_DIR=%q\n' "$GAME_DIR" >> "$NCFG.new"
    mv "$NCFG.new" "$NCFG"
  else
    {
      echo "# DSF Linux native launcher settings. Written by install.sh; edit freely."
      printf 'GAME_DIR=%q\n' "$GAME_DIR"
      echo "# the car to drive: a name from 'dsf-native --list-cars', or part of one"
      echo "CAR=Tanner"
      echo "# window size; F11 toggles full screen"
      echo "SIZE=1280x720"
    } > "$NCFG"
  fi
  cat > "$DATA_HOME/applications/dsf-native.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=Driver: San Francisco (native preview)
Comment=The game on its native Linux engine: free roam, traffic, Shift, menus
Exec=$BIN_DIR/dsf-native
Icon=applications-games
Terminal=false
Categories=Game;
DESKTOP
  say "Done."
  cat <<DONE

  Drive:          dsf-native             (or "Driver: San Francisco (native preview)" in your app menu)
  Main menu:      dsf-native --front-end   (Story > New Game drives)
  First mission:  dsf-native --missions
  Another car:    dsf-native --list-cars, then dsf-native --car "Cop Car 01"
  Keys:           W/S/A/D or arrows, Space handbrake, B look back, C camera, R reset, F11 full screen,
                  Esc pause menu (its Quit ends the game), Left Shift to Shift (Z goes back)
  All options:    dsf-native --help
  Settings:       $NCFG
  Log:            ${XDG_STATE_HOME:-$HOME/.local/state}/$NAPP/last-run.log

DONE
  case ":$PATH:" in *":$BIN_DIR:"*) ;; *) warn "$BIN_DIR is not on your PATH; start it with $BIN_DIR/dsf-native" ;; esac
  exit 0
fi

[ -w "$GAME_DIR" ] || die "$GAME_DIR is not writable (an NTFS drive mounted read-only? remount it read-write or copy the game)"
case "$RUNNER" in wine|umu) ;; *) die "--runner must be wine or umu" ;; esac

have python3 || die "python3 is needed (for the Large Address Aware patch)"
have sha256sum || die "sha256sum is needed"

# ---------------------------------------------------------------- runner
if [ "$RUNNER" = wine ]; then
  have wine || die "Wine is not installed. Install Wine 10.1 or newer (your distribution's or the WineHQ packages), or use --runner umu"
  WINE_VER="$(wine --version 2>/dev/null | sed -E 's/^wine-([0-9]+)\.([0-9]+).*/\1 \2/')"
  read -r WMAJ WMIN <<<"${WINE_VER:-0 0}"
  if [ "$WITH_DXVK" = 1 ] && { [ "${WMAJ:-0}" -lt 10 ] || { [ "$WMAJ" -eq 10 ] && [ "${WMIN:-0}" -lt 1 ]; }; }; then
    warn "Wine $(wine --version) is older than 10.1, which DXVK ${DXVK_VERSION} needs. The game will use WineD3D unless you upgrade Wine."
  fi
else
  have umu-run || die "umu-run (umu-launcher) is not installed. See https://github.com/Open-Wine-Components/umu-launcher"
  WITH_DXVK=0   # Proton ships DXVK
fi

# ---------------------------------------------------------------- DSFRemaster in the game folder
say "Installing the DSFRemaster plugin (DSF Linux $(cat "$HERE/files/VERSION")) into the game folder"
mkdir -p "$GAME_DIR/scripts"
ASI="$GAME_DIR/scripts/DSFRemaster.asi"
if [ -f "$ASI" ] && ! cmp -s "$ASI" "$HERE/files/DSFRemaster.asi"; then
  [ -f "$ASI.bak" ] || cp -p "$ASI" "$ASI.bak"
fi
cp "$HERE/files/DSFRemaster.asi" "$ASI"

INI="$GAME_DIR/scripts/DSFRemaster.ini"
if [ ! -f "$INI" ]; then
  cp "$HERE/files/DSFRemaster.ini" "$INI"
elif ! grep -qi '^\[Linux\]' "$INI"; then
  # keep the user's settings, add the Linux section from our default ini (same line endings as the file)
  if grep -q $'\r' "$INI"; then EOL=$'\r'; else EOL=""; fi
  { printf '%s\n' "$EOL"; sed -n '/^\[Linux\]/,$p' "$HERE/files/DSFRemaster.ini" | sed "s/\r\{0,1\}\$/$EOL/"; } >> "$INI"
fi

if [ ! -f "$GAME_DIR/dinput8.dll" ]; then
  UAL="$GAME_DIR/_DSFRemaster/deps/ultimate-asi-loader-10.0.5/dinput8.dll"
  if [ ! -f "$UAL" ]; then
    say "Downloading Ultimate ASI Loader 10.0.5 (loads DSFRemaster as dinput8.dll)"
    UAL_TMP="$(mktemp -d)"
    if have curl; then curl -fL --retry 3 -o "$UAL_TMP/ual.zip" "$UAL_URL"
    elif have wget; then wget -O "$UAL_TMP/ual.zip" "$UAL_URL"
    else die "curl or wget is needed to download the Ultimate ASI Loader"; fi
    [ "$(sha256_of "$UAL_TMP/ual.zip")" = "$UAL_ZIP_SHA256" ] || die "Ultimate ASI Loader download checksum mismatch"
    python3 -I -c 'import sys, zipfile; open(sys.argv[2], "wb").write(zipfile.ZipFile(sys.argv[1]).read("dinput8.dll"))' \
      "$UAL_TMP/ual.zip" "$UAL_TMP/dinput8.dll"
    UAL="$UAL_TMP/dinput8.dll"
  fi
  [ "$(sha256_of "$UAL")" = "$UAL_DINPUT8_SHA256" ] || die "$UAL does not match the expected Ultimate ASI Loader 10.0.5 checksum"
  cp "$UAL" "$GAME_DIR/dinput8.dll"
  [ -n "${UAL_TMP:-}" ] && rm -rf "$UAL_TMP"
fi
if [ ! -f "$GAME_DIR/SDL3.dll" ] && [ -f "$GAME_DIR/_DSFRemaster/deps/SDL3-3.4.20-x86/SDL3.dll" ]; then
  cp "$GAME_DIR/_DSFRemaster/deps/SDL3-3.4.20-x86/SDL3.dll" "$GAME_DIR/SDL3.dll"
fi

# ---------------------------------------------------------------- Large Address Aware
LAA_STATE="$(python3 -I - "$GAME_DIR/Driver.exe" <<'PY'
import struct, sys
p = sys.argv[1]
with open(p, 'rb') as f: d = f.read(4096)
if d[:2] != b'MZ': print('bad'); sys.exit()
pe = struct.unpack_from('<I', d, 0x3c)[0]
if d[pe:pe+4] != b'PE\0\0' or struct.unpack_from('<H', d, pe+4)[0] != 0x14c: print('bad'); sys.exit()
print('set' if struct.unpack_from('<H', d, pe+22)[0] & 0x20 else 'clear')
PY
)"
case "$LAA_STATE" in
  set) say "Driver.exe is already Large Address Aware" ;;
  clear)
    say "Patching Driver.exe to be Large Address Aware (4 GB instead of 2 GB)"
    [ -f "$GAME_DIR/Driver.exe.orig" ] || cp -p "$GAME_DIR/Driver.exe" "$GAME_DIR/Driver.exe.orig"
    python3 -I - "$GAME_DIR/Driver.exe" <<'PY'
import struct, sys
p = sys.argv[1]
with open(p, 'r+b') as f:
    d = f.read(4096)
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    ch = struct.unpack_from('<H', d, pe+22)[0] | 0x20
    f.seek(pe+22); f.write(struct.pack('<H', ch))
PY
    ;;
  *) die "Driver.exe is not a 32-bit PE file" ;;
esac

# ---------------------------------------------------------------- Wine prefix
mkdir -p "$(dirname "$PREFIX")"
export WINEPREFIX="$PREFIX" WINEDEBUG=-all
if [ "$RUNNER" = wine ]; then
  if [ ! -f "$PREFIX/system.reg" ]; then
    say "Creating Wine prefix in $PREFIX"
    # skip the Mono / Gecko download prompts: the game needs neither
    WINEDLLOVERRIDES="mscoree,mshtml=" wineboot -u >/dev/null 2>&1 || die "wineboot failed"
    wineserver -w || true
  fi
  SYS32="$PREFIX/drive_c/windows/syswow64"
  [ -d "$SYS32" ] || SYS32="$PREFIX/drive_c/windows/system32"   # 32-bit prefix

  if [ "$WITH_DXVK" = 1 ]; then
    say "Installing DXVK ${DXVK_VERSION} (32-bit d3d9.dll) into the prefix"
    TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
    if [ -z "$DXVK_TARBALL" ]; then
      DXVK_TARBALL="$TMP/dxvk.tar.gz"
      if have curl; then curl -fL --retry 3 -o "$DXVK_TARBALL" "$DXVK_URL"
      elif have wget; then wget -O "$DXVK_TARBALL" "$DXVK_URL"
      else die "curl or wget is needed to download DXVK (or pass --dxvk-tarball)"; fi
    fi
    [ "$(sha256_of "$DXVK_TARBALL")" = "$DXVK_TAR_SHA256" ] || die "DXVK download checksum mismatch"
    tar -xzf "$DXVK_TARBALL" -C "$TMP" "dxvk-${DXVK_VERSION}/x32/d3d9.dll"
    [ "$(sha256_of "$TMP/dxvk-${DXVK_VERSION}/x32/d3d9.dll")" = "$DXVK_D3D9_X32_SHA256" ] || die "DXVK d3d9.dll checksum mismatch"
    # keep Wine's own d3d9 next to it so the launcher can fall back to WineD3D at any time
    [ -f "$SYS32/d3d9.dll.wine" ] || { [ -f "$SYS32/d3d9.dll" ] && cp -p "$SYS32/d3d9.dll" "$SYS32/d3d9.dll.wine"; } || true
    install -m 0644 "$TMP/dxvk-${DXVK_VERSION}/x32/d3d9.dll" "$SYS32/d3d9.dll"
    echo "$DXVK_VERSION" > "$PREFIX/.dsf-dxvk-version"
  fi

  if [ "$WITH_D3DCOMPILER" = 1 ]; then
    if have winetricks; then
      say "Installing Microsoft d3dcompiler_47 with winetricks (DSFRemaster compiles its FSR/FXAA shaders with it)"
      winetricks -q d3dcompiler_47 >/dev/null 2>&1 || warn "winetricks d3dcompiler_47 failed; Wine's built-in compiler will be used (shaders may fall back to simpler filters)"
    else
      warn "winetricks not found: DSFRemaster will use Wine's built-in d3dcompiler. If the log shows 'Shader compile failed', install winetricks and run: WINEPREFIX=\"$PREFIX\" winetricks -q d3dcompiler_47"
    fi
  fi
fi

# ---------------------------------------------------------------- launcher, config, menu entry
say "Installing the launcher"
mkdir -p "$BIN_DIR" "$CONFIG_HOME/$APP" "$DATA_HOME/$APP" "$DATA_HOME/applications"
install -m 0755 "$HERE/dsf-linux" "$BIN_DIR/dsf-linux"
install -m 0644 "$HERE/dxvk.conf" "$DATA_HOME/$APP/dxvk.conf"
CFG="$CONFIG_HOME/$APP/config"
{
  echo "# DSF Linux (Wine) launcher settings. Written by install.sh; edit freely."
  printf 'GAME_DIR=%q\n' "$GAME_DIR"
  printf 'WINEPREFIX=%q\n' "$PREFIX"
  printf 'RUNNER=%q\n' "$RUNNER"
  echo "# auto = DXVK when the GPU has Vulkan 1.4, else WineD3D | dxvk | wined3d"
  echo "RENDERER=auto"
  echo "# run through gamemoderun when it is installed (1/0)"
  echo "GAMEMODE=1"
  echo "# Proton build for --runner umu (umu downloads it on first start)"
  echo "PROTONPATH=GE-Proton"
} > "$CFG"

cat > "$DATA_HOME/applications/dsf-linux.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Driver: San Francisco
Comment=Driver: San Francisco with DSFRemaster (Wine)
Exec=$BIN_DIR/dsf-linux
Icon=applications-games
Terminal=false
Categories=Game;
EOF

say "Done."
cat <<EOF

  Start the game:      dsf-linux            (or "Driver: San Francisco" in your app menu)
  Force a renderer:    dsf-linux --wined3d  |  dsf-linux --dxvk
  FPS overlay:         dsf-linux --hud
  DSFRemaster log:     $GAME_DIR/scripts/DSFRemaster.log
  Launcher log:        ${XDG_STATE_HOME:-$HOME/.local/state}/$APP/last-run.log
  Settings:            $CFG

EOF
case ":$PATH:" in *":$BIN_DIR:"*) ;; *) warn "$BIN_DIR is not on your PATH; start the game with $BIN_DIR/dsf-linux" ;; esac
