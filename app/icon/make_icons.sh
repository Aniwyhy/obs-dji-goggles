#!/bin/sh
# Regenerates app/icon/AppIcon.icns (macOS) and app/win/AppIcon.ico (Windows)
# from make_icon.m. Run on macOS; the results are committed.
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d)
clang -fobjc-arc -framework AppKit make_icon.m -o "$tmp/make_icon"
"$tmp/make_icon" "$tmp/icon_1024.png"

set_dir="$tmp/AppIcon.iconset"
mkdir "$set_dir"
for s in 16 32 128 256 512; do
	sips -z $s $s "$tmp/icon_1024.png" --out "$set_dir/icon_${s}x${s}.png" >/dev/null
	d=$((s * 2))
	sips -z $d $d "$tmp/icon_1024.png" --out "$set_dir/icon_${s}x${s}@2x.png" >/dev/null
done
iconutil -c icns "$set_dir" -o AppIcon.icns

# Windows .ico with PNG-compressed entries (Vista+)
for s in 16 24 32 48 64 128 256; do
	sips -z $s $s "$tmp/icon_1024.png" --out "$tmp/ico_$s.png" >/dev/null
done
python3 - "$tmp" ../win/AppIcon.ico <<'EOF'
import struct, sys
tmp, out = sys.argv[1], sys.argv[2]
sizes = [16, 24, 32, 48, 64, 128, 256]
pngs = [open(f"{tmp}/ico_{s}.png", "rb").read() for s in sizes]
data = struct.pack("<HHH", 0, 1, len(sizes))
offset = 6 + 16 * len(sizes)
for s, p in zip(sizes, pngs):
    data += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(p), offset)
    offset += len(p)
open(out, "wb").write(data + b"".join(pngs))
EOF
rm -rf "$tmp"
echo "wrote AppIcon.icns and ../win/AppIcon.ico"
