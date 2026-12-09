#!/bin/sh
# Run the same short local clips for each revision with the Factory harness.
set -eu
if [ "$#" -ne 4 ]; then
    echo "Usage: factory_benchmark.sh LABEL MRPLAY PROFILE OUTPUT_DIR" >&2
    exit 2
fi
label=$1
exe=$2
profile=$3
out=$4
factory=${AMIGA_FACTORY:-"$HOME/dev/scripts/amiga"}
hdf=${AMIGA_TEST_HDF:-"$HOME/amiga/hdf/os322-dev.hdf"}
backend=${MINTVID_BACKEND:---aga --c2p}
root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
assets=${MINTVID_ASSETS:-"$root/tests/assets"}
mkdir -p "$out"
status=0
for clip in test_mpeg1_mp2.mpg test_mpeg2.ts test_h264_aac.mkv test_h263.avi \
    test_wmv2.avi test_cinepak.avi; do
    name=${clip#test_}
    name=${name%.*}
    rc=0
    "$factory" test run "$exe" -p "$profile" --gpu off --hdf "$hdf" --pre LoadWB \
        --mode perf --file "$assets/$clip" --args "$clip $backend --benchmark" \
        --expect-rc 0 --expect-stdout 'benchmark: elapsed=.*stopped=eof' \
        --timeout "${MINTVID_TEST_TIMEOUT:-90}" --name "mintvid-$label-$name" \
        --json > "$out/$name.json" || rc=$?
    case "$rc" in
        0) ;;
        3) if [ "$status" -eq 0 ]; then status=3; fi ;;
        *) status=1 ;;
    esac
done
exit "$status"
