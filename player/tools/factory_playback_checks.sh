#!/bin/sh
# Factory regression suite for the 68040 package on Workbench 3.2.2.
set -eu
if [ "$#" -ne 3 ]; then
    echo "Usage: factory_playback_checks.sh MRPLAY CORPUS_DIR OUTPUT_DIR" >&2
    exit 2
fi
exe=$1
corpus=$2
out=$3
factory=${AMIGA_FACTORY:-"$HOME/dev/scripts/amiga"}
hdf=${AMIGA_TEST_HDF:-"$HOME/amiga/hdf/os322-dev.hdf"}
root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$out"

run() {
    name=$1
    shift
    "$factory" test run "$exe" -p rtg-ks322 --gpu off --hdf "$hdf" --pre LoadWB \
        --timeout 120 --name "mintvid-$name" --json "$@" > "$out/$name.json"
}

run controls --file "$corpus/seek-vbr.mkv" \
    --args 'seek-vbr.mkv --aga --c2p --benchmark --loop' \
    --input "$root/tests/factory/playback-controls.input" --expect-rc 0 \
    --expect-stdout 'benchmark seek: completed=[1-9]'
run corrupt --file "$corpus/corrupt.avi" --args 'corrupt.avi --aga --benchmark' \
    --expect-rc 10 --expect-stdout 'cannot open stream|unsupported container'
run truncated --file "$corpus/truncated.mkv" --args 'truncated.mkv --aga --benchmark' \
    --expect-rc 10 --expect-stdout 'cannot open stream|unsupported container'

# Warm the display and libraries before sampling memory across relaunches.
# The final run is observed by the Factory as usual. Pre-run output is kept
# in the run's test volume and checked separately below.
run reopen --file "$root/tests/assets/test_cinepak.avi" --pre 'CD AMIGATEST:' \
    --pre 'mrplay >out/warm.txt test_cinepak.avi --p96 --fullscreen --benchmark' \
    --pre 'memstat before >out/warm-memory.txt' \
    --pre 'mrplay >out/cycle1.txt test_cinepak.avi --p96 --fullscreen --benchmark' \
    --pre 'mrplay >out/cycle2.txt test_cinepak.avi --p96 --fullscreen --benchmark' \
    --args 'test_cinepak.avi --p96 --fullscreen --benchmark' \
    --expect-rc 0 --expect-stdout 'benchmark: elapsed=.*stopped=eof'

python3 - "$out/reopen.json" <<'PY'
import json
from pathlib import Path
import sys

with open(sys.argv[1], encoding="utf-8") as report:
    result = json.load(report)
run_output = Path(result["results_dir"]) / "amigatest/out"
for name in ("warm.txt", "cycle1.txt", "cycle2.txt", "stdout.txt"):
    log = (run_output / name).read_text(encoding="latin-1")
    if not all(marker in log for marker in ("stopped=eof", "shutdown: complete")):
        raise SystemExit(f"{name}: playback or teardown did not complete")
print(f"Four playback and teardown cycles completed. Memory samples: {run_output}")
PY
