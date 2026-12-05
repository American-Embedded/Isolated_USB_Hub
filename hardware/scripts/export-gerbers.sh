#!/usr/bin/env bash
# Export gerbers + drill files for the board using KiCad nightly in Docker.
# Usage: hardware/scripts/export-gerbers.sh
# Output: hardware/fab/gerbers/*, hardware/fab/Isolated_USB_Hub_gerbers.zip,
#         hardware/fab/kicad-version.txt
set -euo pipefail

HW_DIR="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${KICAD_IMAGE:-kicad-nightly-local}"
BOARD="Isolated_USB_Hub.kicad_pcb"
LAYERS="F.Cu,In1.Cu,In2.Cu,In3.Cu,In4.Cu,B.Cu,F.Paste,B.Paste,F.Silkscreen,B.Silkscreen,F.Mask,B.Mask,Edge.Cuts"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  docker build -t "$IMAGE" "$HW_DIR/docker"
fi

rm -rf "$HW_DIR/fab"
mkdir -p "$HW_DIR/fab/gerbers"

docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp \
  -v "$HW_DIR":/project -w /project "$IMAGE" sh -euc "
    kicad-cli-nightly version > fab/kicad-version.txt
    kicad-cli-nightly pcb export gerbers -o fab/gerbers/ --layers '$LAYERS' \
      --subtract-soldermask '$BOARD'
    kicad-cli-nightly pcb export drill -o fab/gerbers/ --format excellon \
      --excellon-separate-th --generate-map --map-format gerberx2 '$BOARD'
  "

(cd "$HW_DIR/fab" && zip -jq Isolated_USB_Hub_gerbers.zip gerbers/*)
echo "KiCad $(cat "$HW_DIR/fab/kicad-version.txt"): $HW_DIR/fab/Isolated_USB_Hub_gerbers.zip"
