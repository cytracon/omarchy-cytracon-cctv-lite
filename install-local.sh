#!/usr/bin/env bash
# Build and install CCTV Lite (Blood native) for the current user on Omarchy / Arch Linux.
# Does not overwrite ~/.config/cctv-lite/config.yaml.
set -euo pipefail

export PATH="$HOME/.blood/bin:$PATH"
ROOT="$(cd "$(dirname "$0")" && pwd)"
BIN_DIR="${XDG_BIN_HOME:-$HOME/.local/bin}"
APP_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
ICON_BASE="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor"
OUT_BIN_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/blood-apps/bin"
APP_ID="com.bbachmann.cctv-lite"
PKG_NAME="cctv-lite"

echo "==> CCTV Lite (Blood native, user-local)"
for req in blood clang lld; do
  if ! command -v "$req" >/dev/null 2>&1; then
    echo "ERROR: '$req' is required to build CCTV Lite." >&2
    exit 1
  fi
done

mkdir -p "$BIN_DIR" "$APP_DIR" "$OUT_BIN_DIR"

echo "==> Building cctv-lite-blood..."
(
  cd "$ROOT"
  blood check
  blood build cctv_lite.main --opt 1 -o "$OUT_BIN_DIR/cctv-lite-blood"
)
chmod 0755 "$OUT_BIN_DIR/cctv-lite-blood"
ln -sfn "$OUT_BIN_DIR/cctv-lite-blood" "$BIN_DIR/${PKG_NAME}"

SVG_SRC="$ROOT/data/icons/cctv-lite.svg"
if [[ -f "$SVG_SRC" ]]; then
  install -D -m 644 "$SVG_SRC" "$ICON_BASE/scalable/apps/${APP_ID}.svg"
  install -D -m 644 "$SVG_SRC" "$ICON_BASE/scalable/apps/${PKG_NAME}.svg"
fi

rm -f "$APP_DIR/${PKG_NAME}.desktop"
install -m 644 "$ROOT/data/${APP_ID}.desktop" "$APP_DIR/${APP_ID}.desktop"
desk="$APP_DIR/${APP_ID}.desktop"
sed -i "s|^Exec=.*|Exec=$BIN_DIR/${PKG_NAME}|" "$desk"
sed -i "s|^Icon=.*|Icon=${APP_ID}|" "$desk"

if command -v update-desktop-database >/dev/null; then
  update-desktop-database "$APP_DIR" 2>/dev/null || true
fi
if command -v gtk-update-icon-cache >/dev/null; then
  gtk-update-icon-cache -f -t "$ICON_BASE" 2>/dev/null || true
fi

CFG="${XDG_CONFIG_HOME:-$HOME/.config}/cctv-lite/config.yaml"
if [[ -f "$CFG" ]]; then
  echo "==> Keeping existing user config $CFG (not overwritten)"
else
  echo "==> No config yet. Copy data/config.yaml.example to $CFG and fill in locally."
fi

echo
echo "Installed:"
echo "  binary : $OUT_BIN_DIR/cctv-lite-blood -> $BIN_DIR/${PKG_NAME}"
echo "  desktop: $APP_DIR/${APP_ID}.desktop"
echo "Start with:  ${PKG_NAME}"
