#!/bin/bash
# Index splits under load: R MPI ranks create files in one directory, each
# deleting every other one it made, while the driver splits the directory's
# index at a tiny threshold. Afterwards "h5rados check" must find every file
# indexed with its final size, no deleted file indexed and every entry in the
# right fragment, and "ls" must list each file once, in order.
#
# Copyright (c) 2026 Clyso Technologies Inc.
#
#   tests/split_stress.sh [ROUNDS] [RANKS] [FILES_PER_RANK]
# Needs: CEPH_CONF, a parallel build in build-par, mpirun, the rados CLI (RADOS).
set -eu
ROUNDS=${1:-3} RANKS=${2:-16} K=${3:-500}
cd "$(dirname "$0")/.."
POOL=${POOL:-h5} NS=${NS:-splittest}
RADOS=${RADOS:-rados}
T="build-par/h5rados -p $POOL -N $NS"
export HDF5_PLUGIN_PATH=$PWD/build-par HDF5_DRIVER_CONFIG="pool=$POOL,namespace=$NS,writeback=1"
export H5RADOS_SPLIT_KEYS=${H5RADOS_SPLIT_KEYS:-200} H5RADOS_SPLIT_SAMPLE=${H5RADOS_SPLIT_SAMPLE:-50}
export STORM_FLAT=1 STORM_DEL=1

wipe() { $RADOS -p "$POOL" -N "$NS" ls | xargs -r -n 100 $RADOS -p "$POOL" -N "$NS" rm; }

for round in $(seq "$ROUNDS"); do
    wipe
    mpirun --oversubscribe -n "$RANKS" -x CEPH_CONF -x HDF5_PLUGIN_PATH -x HDF5_DRIVER_CONFIG \
        -x H5RADOS_SPLIT_KEYS -x H5RADOS_SPLIT_SAMPLE -x STORM_FLAT -x STORM_DEL bench/storm flat "$K"
    $T check
    want=$((RANKS * K / 2))
    got=$($T ls flat | wc -l)
    [ "$got" -eq "$want" ] || { echo "round $round: ls lists $got files, want $want"; exit 1; }
    $T ls flat | sort -c
    nfr=$($RADOS -p "$POOL" -N "$NS" ls | grep -c '^h5rados\.d\.')
    echo "round $round: OK ($want files, $nfr index fragments)"
done
# reshard from the tool: split the directory further at a lower limit
$T reshard -t 50
$T check
echo "reshard: OK ($($RADOS -p "$POOL" -N "$NS" ls | grep -c '^h5rados\.d\.') index fragments)"
wipe
