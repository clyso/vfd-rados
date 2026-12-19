#!/bin/bash
# Parallel HDF5 through vfd-rados: file per rank, one shared file (with and
# without collective metadata), a serial reader of the shared file, and index
# splits under concurrent creates and deletes.
#
# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
#
# Needs a build against a parallel HDF5 (BUILD), mpirun (MPIRUN, default
# "mpirun --oversubscribe"; the environment must reach the ranks, as it does
# for local runs), and what tests/lib.sh needs. RANKS defaults to 4.
. "$(dirname "$0")/lib.sh"
MPIRUN=${MPIRUN:-mpirun --oversubscribe}
RANKS=${RANKS:-4}
P=262144 # particles per rank: 8 MiB per rank

echo "## VPIC-style write/read, verified"
expect "file per rank" 0 "$(rc $MPIRUN -n "$RANKS" "$BUILD/vpic_bench" vfd /par/fpp $P 50)"
expect "shared file" 0 "$(rc $MPIRUN -n "$RANKS" "$BUILD/vpic_bench" vfdsh /par/shared $P 50)"
expect "shared file, collective metadata" 0 "$(COLLMD=1 rc $MPIRUN -n "$RANKS" "$BUILD/vpic_bench" vfdsh /par/shared_cm $P 50)"
st=$($T stat par/shared)
echo "$st" | grep -q "not locked" && ok "shared file unlocked after close" || fail "shared file lock: $st"
if python3 -c "import h5py" 2>/dev/null; then
    out=$(python3 "$ROOT/bench/check_shared.py" par/shared $P "$RANKS" 2>&1)
    echo "$out" | grep -q "OK$" && ok "serial h5py reads the parallel-written file" || fail "check_shared: $out"
fi

echo "## index splits under concurrent creates and deletes"
# every rank in one directory, deleting every other file it made; tiny split
# threshold and pages so the directory splits several times while it fills,
# in many slices, with deletes landing mid-split (it usually ends mid-split)
out=$(H5RADOS_SPLIT_KEYS=20 H5RADOS_SPLIT_SAMPLE=3 H5RADOS_SPLIT_PAGE=3 STORM_FLAT=1 STORM_DEL=1 \
    $MPIRUN -n "$RANKS" "$BUILD/storm" flat 300 2>&1)
echo "$out" | grep -q "^storm" && ok "storm" || fail "storm: $out"
expect "check: nothing lost, stale or misplaced" 0 "$(rc $T check)"
expect "every remaining file listed once" $((RANKS * 150)) "$($T ls flat | wc -l | tr -d ' ')"
expect "listing sorted" 0 "$(rc sort -c <($T ls flat))"
nfr=$($RADOS ls | grep -c '^h5rados\.d\.')
[ "$nfr" -gt 4 ] && ok "the directory split ($nfr index objects)" || fail "the directory did not split ($nfr index objects)"
finish
