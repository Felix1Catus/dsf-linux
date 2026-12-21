#!/usr/bin/env bash
# Removes the DSF Linux (Wine) launcher, menu entry and settings.
#   ./uninstall.sh                 keep the Wine prefix and the game folder as they are
#   ./uninstall.sh --purge-prefix  also delete the Wine prefix (the game's saves live in ~/Documents, not there)
# The game folder is left alone: DSFRemaster, dinput8.dll and the Large Address Aware patch work on
# Windows too. Use _DSFRemaster/uninstall.ps1 on Windows to remove them, or restore Driver.exe.orig.
#   ./uninstall.sh --native        remove the native engine (preview) instead: its files, launcher,
#                                  menu entry and settings (it never touched the game folder)
set -euo pipefail
if [ "${1:-}" = --native ]; then
  NAPP=dsf-linux-native
  CONFIG_HOME="${XDG_CONFIG_HOME:-$HOME/.config}"
  DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
  BIN_DIR="${DSF_BIN_DIR:-$HOME/.local/bin}"
  if [ -L "$BIN_DIR/dsf-native" ]; then rm -f "$BIN_DIR/dsf-native"; fi
  rm -f "$DATA_HOME/applications/dsf-native.desktop"
  rm -rf "${DATA_HOME:?}/${NAPP:?}" "${CONFIG_HOME:?}/${NAPP:?}"
  echo "DSF Linux native engine removed."
  exit 0
fi
APP=dsf-linux-wine
CONFIG_HOME="${XDG_CONFIG_HOME:-$HOME/.config}"
DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
BIN_DIR="${DSF_BIN_DIR:-$HOME/.local/bin}"
PREFIX="$DATA_HOME/$APP/prefix"
CFG="$CONFIG_HOME/$APP/config"
if [ -f "$CFG" ]; then
  P="$(bash -c '. "$1"; printf %s "${WINEPREFIX:-}"' _ "$CFG")"
  [ -n "$P" ] && PREFIX="$P"
fi
rm -f "$BIN_DIR/dsf-linux" "$DATA_HOME/applications/dsf-linux.desktop" "$DATA_HOME/$APP/dxvk.conf"
rm -rf "${CONFIG_HOME:?}/${APP:?}"
if [ "${1:-}" = --purge-prefix ]; then
  case "$PREFIX" in */"$APP"/prefix|*/"$APP"/prefix/) rm -rf "$PREFIX" ;; *) echo "Not deleting custom prefix $PREFIX; remove it yourself." ;; esac
fi
rmdir "$DATA_HOME/$APP" 2>/dev/null || true
echo "DSF Linux (Wine) removed."
