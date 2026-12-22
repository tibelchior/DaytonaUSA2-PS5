#!/bin/bash
# Packs the built title into dist/DaytonaUSA2-PS5-v<version>.zip: the title only, with none of the game's files.
#   tools/package-release.sh 1.0.0
# Run ./build.sh title first. The zip holds one folder, PPSA99811:
#   eboot.bin, sce_sys/, sce_module/, licenses/, data/ (empty), pc/ (empty but for a note)
# Needs Docker: licence texts are copied from the sources in the build volume (BUILD_VOLUME).
# The player adds ui/ from the PC release and the arcade ROM sets to pc/.
set -euo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
source "$HERE/tools/pins.env"
VERSION=${1:?usage: tools/package-release.sh <version>}
SRC=$HERE/dist/$TITLE_ID
[ -f "$SRC/eboot.bin" ] || { echo "error: no title: run ./build.sh title first" >&2; exit 1; }
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT
T=$STAGE/$TITLE_ID
mkdir -p "$T/pc" "$T/data" "$T/licenses"
cp "$SRC/eboot.bin" "$T/"
cp -R "$SRC/sce_sys" "$SRC/sce_module" "$T/"
cat > "$T/pc/PUT_THE_GAME_FILES_HERE.txt" <<'TXT'
Put these into this folder, with exactly these names:

1. ui/           the whole ui folder from DaytonaUSA2-0.0.18-PC.zip, downloaded from
                 https://github.com/wanszai/DaytonaUSA2/releases/tag/0.0.18
2. dayto2pe.zip  the arcade set of Daytona USA 2 Power Edition (required)
3. daytona2.zip  the arcade set of Daytona USA 2 (optional: an extra track)
4. scud.zip      Scud Race, MAME parent set, epr-19688.17 to epr-19691.20 (optional: an extra track)

No game file comes with this release. Use your own copies.
TXT
cp "$HERE/LICENSE" "$HERE/LICENSING.md" "$T/licenses/"
docker run --rm -v "${BUILD_VOLUME:-daytona2-ps5-build}":/build:ro -v "$T/licenses":/out alpine sh -c 'set -e
    cp /build/tree-daytona2/SDL2/LICENSE.txt /out/SDL2.txt
    cp /build/PS5_Vulkan/.deps/work/radv-src/licenses/MIT /out/Mesa-MIT.txt
    cp /build/PS5_Vulkan/.deps/work/radv-src/docs/license.rst /out/Mesa-license.rst
    cp /build/PS5_PayloadSDK/LICENSE /out/PS5_PayloadSDK-GPL-3.0.txt'
find "$STAGE" -name .DS_Store -delete
# nothing of the game's files or from a run may ship
bad=$(cd "$T" && find . -type f \( -path './data/*' -o \( -path './pc/*' ! -name PUT_THE_GAME_FILES_HERE.txt \) \
    -o -iname '*.zip' -o -iname '*.exe' -o -iname '*.dll' -o -iname '*.log' -o -iname '*.rec' -o -iname '*.nv' \))
[ -z "$bad" ] || { echo "error: files that must not ship:" >&2; echo "$bad" >&2; exit 1; }
OUT=$HERE/dist/DaytonaUSA2-PS5-v$VERSION.zip
rm -f "$OUT"
(cd "$STAGE" && zip -qr "$OUT" "$TITLE_ID")
echo "wrote $OUT ($(du -h "$OUT" | cut -f1))"
unzip -Z1 "$OUT"
