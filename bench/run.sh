#!/bin/bash
# One VPIC-style run of bench/vpic_bench (see the top of vpic_bench.c).
#
# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
#
#   bench/run.sh MODE RANKS PARTICLES_PER_RANK META_DATASETS NAME
#
# Settings (environment):
#   BUILD        a build against a parallel HDF5 (default: ./build)
#   CEPH_CONF    the cluster's ceph.conf
#   BENCH_POOL   pool for the vfd/vfdsh modes (default: h5bench)
#   BENCH_NS     RADOS namespace for them (default: none)
#   MPIRUN       default "mpirun --oversubscribe"; the environment must
#                reach the ranks (true for local runs; for others, export
#                these variables through your launcher)
#   COLLMD=1     vfdsh: collective metadata reads and writes
#   VOL_BENCH    mode vol: a vpic_bench built with -DWITH_VOL_RADOS against
#                HDFGroup/vol-rados, configured by HDF5_RADOS_CONF,
#                HDF5_RADOS_POOL and HDF5_RADOS_ID
# For mpio and fpp, NAME is a local or parallel-filesystem path.
set -eu
[ $# -eq 5 ] || { sed -n 2,23p "$0" | sed 's/^# \{0,1\}//'; exit 2; }
MODE=$1 RANKS=$2 PART=$3 META=$4 NAME=$5
ROOT=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$ROOT/build}
MPIRUN=${MPIRUN:-mpirun --oversubscribe}
export HDF5_PLUGIN_PATH=$BUILD
export HDF5_DRIVER_CONFIG="pool=${BENCH_POOL:-h5bench}${BENCH_NS:+,namespace=$BENCH_NS}"
B=$BUILD/vpic_bench
[ "$MODE" = vol ] && B=${VOL_BENCH:?mode vol needs VOL_BENCH}
exec $MPIRUN -n "$RANKS" "$B" "$MODE" "$NAME" "$PART" "$META"
