#!/bin/sh
# Installs the DJI Goggles plugin into OBS for the current user.
# First run: right-click this file > Open (macOS blocks unsigned scripts on double-click).
set -e
cd "$(dirname "$0")"
DEST="$HOME/Library/Application Support/obs-studio/plugins"
mkdir -p "$DEST"
rm -rf "$DEST/dji-goggles.plugin"
cp -R dji-goggles.plugin "$DEST/"
# Downloaded files are quarantined; OBS won't load a quarantined plugin.
xattr -dr com.apple.quarantine "$DEST/dji-goggles.plugin" 2>/dev/null || true
xattr -d com.apple.quarantine goggles-send 2>/dev/null || true
echo
echo "Installed: $DEST/dji-goggles.plugin"
echo "Restart OBS, then use Tools > DJI Goggles: Start / Stop."
echo
