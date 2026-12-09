#!/bin/sh
# Use one disposable Workbench snapshot for every reopen. A fresh emulator
# for each playback would hide leaked AmigaOS resources.
set -eu
player=${1:?usage: factory_reopen.sh MRPLAY CYCLES_AVI RESULT_JSON}
clip=${2:?expected the cycles.avi fixture from gen_smooth_corpus.sh}
result=${3:?expected a path for the Factory run JSON}
factory=${AMIGA_FACTORY:-"$HOME/dev/scripts/amiga"}
hdf=${MINTVID_HDF:-"$HOME/amiga/hdf/os322-dev.hdf"}
name=${MINTVID_TEST_NAME:-mintvid-reopen-50}
exe=${player##*/}
media=${clip##*/}
set -- "$factory" test run "$player" -p rtg-ks322 --hdf "$hdf" --pre LoadWB \
    --stack 320000 --mode perf --gpu off --file "$clip" --name "$name" \
    --pre 'CD AMIGATEST:' \
    --pre "$exe >out/cycle-warm.txt $media --aga --benchmark" \
    --pre 'memstat warmed >out/reopen-before.txt'
i=1
while [ "$i" -le 50 ]; do
    set -- "$@" --pre "$exe >out/cycle-$i.txt $media --aga --benchmark"
    i=$((i + 1))
done
"$@" --pre 'memstat after >out/reopen-after.txt' --json --boot-timeout 280 \
    --timeout 360 --expect-rc 0 --expect-stdout 'stopped=eof' \
    --args "$media --aga --benchmark" >"$result"
python3 - "$result" <<'PY'
import json
from pathlib import Path
import re
import sys

report = json.loads(Path(sys.argv[1]).read_text())
out = Path(report['results_dir']) / 'amigatest' / 'out'
for index in range(1, 51):
    log = (out / f'cycle-{index}.txt').read_text('latin-1')
    if not re.search(r'benchmark:.*decoded=6 presented=6 dropped=0.*stopped=eof', log):
        raise SystemExit(f'reopen {index} failed: {out / f"cycle-{index}.txt"}')

def totals(name):
    log = (out / f'reopen-{name}.txt').read_text('latin-1')
    return tuple(map(int, re.search(r'chip=(\d+) fast=(\d+) total=(\d+)', log).groups()))

before, after = totals('before'), totals('after')
lost = before[2] - after[2]
print(f'50 complete playbacks. Chip/Fast/total bytes before {before}, after {after}.')
if lost > 16 * 1024:
    raise SystemExit(f'Free RAM decreased by {lost} bytes')
PY
