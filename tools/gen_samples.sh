#!/usr/bin/env bash
# Renders the sample scenes of the Bronnikov, wormhole (M4) and tidal-forces (M3) work into docs/samples: pictures
# and videos, each with its .render.yaml sidecar (the exact settings, to reproduce it). See docs/samples/README.md.
#
# Usage: tools/gen_samples.sh [name ...]      (default: all; names as in the list below)
# Env:   BIN (default build/MoleHole), OUT (default docs/samples), W/H for pictures (1280x720), VW/VH for videos
#        (960x540), FPS (30). Videos need ffmpeg.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
BIN=${BIN:-build/MoleHole}
OUT=${OUT:-docs/samples}
W=${W:-1280} H=${H:-720} VW=${VW:-960} VH=${VH:-540} FPS=${FPS:-30}
mkdir -p "$OUT"

image() { local name=$1; shift; echo "== $name.png"; "$BIN" --export-image "$OUT/$name.png" --width "$W" --height "$H" --scene-camera "$@" > "$OUT/.$name.log" 2>&1; }
video() { local name=$1; shift; echo "== $name.mp4"; "$BIN" --export-video "$OUT/$name.mp4" --width "$VW" --height "$VH" --fps "$FPS" --scene-camera "$@" > "$OUT/.$name.log" 2>&1; }

render() {
    case "$1" in
    # Bronnikov's regular black hole, light on the NED effective metric; then the same with metric light on the right
    bronnikov) image bronnikov --scene templates/bronnikov.yaml ;;
    bronnikov-compare) image bronnikov-compare --scene templates/bronnikov.yaml --set compare.overrides=spacetime.ned_photons=false ;;
    # Interstellar's wormhole; its two universes told apart by the checkerboard sky, with the embedding diagram
    wormhole) image wormhole --scene templates/wormhole.yaml --profile Traced ;;
    wormhole-universes) image wormhole-universes --scene templates/wormhole.yaml --profile Traced --set debug.sky=Checkerboard \
                                                 --set overlay.wormhole_embedding=true ;;
    wormhole-approach) video wormhole-approach --scene templates/wormhole-approach.yaml --profile Lensed --duration 10 ;;
    # The equilibrium ocean tide of a shallow ocean world, still and rocking
    ocean-tide) image ocean-tide --scene templates/ocean-tide.yaml --profile Lensed ;;
    ocean-tide-rocking) video ocean-tide-rocking --scene templates/ocean-tide.yaml --profile Lensed --duration 12 --time-scale 1 ;;
    # A moon falling through its Roche limit, seen from a camera falling alongside
    roche-fall) video roche-fall --scene templates/roche-fall.yaml --profile Lensed --duration 10 --time-scale 30 ;;
    *) echo "unknown sample: $1" >&2; return 2 ;;
    esac
}

ALL=(bronnikov bronnikov-compare wormhole wormhole-universes wormhole-approach ocean-tide ocean-tide-rocking roche-fall)
for name in "${@:-${ALL[@]}}"; do render "$name"; done
