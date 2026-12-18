#!/bin/bash
# The VFD-vs-VOL comparison: every mode at 1, 4, 8 and 16 ranks.
#
# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
#
#   CEPH_CONF=... BENCH_POOL=h5bench bench/matrix.sh
#
# Settings as for bench/run.sh, plus:
#   MODES        default "vfdsh vfd mpio fpp" (add vol with VOL_BENCH set)
#   RANKS        default "1 4 8 16"
#   P, M         particles per rank (default 4194304 = 128 MiB a rank) and
#                metadata datasets (default 2000)
#   LOCAL_DIR    where mpio and fpp write (default /dev/shm: the in-memory
#                upper bound; use a parallel filesystem for a real comparison)
#   RADOS        the rados CLI (default rados)
# The vfd modes run in a namespace of their own, removed after each run. The
# vol mode writes to HDF5_RADOS_POOL's default namespace and is NOT cleaned
# up: give it a scratch pool.
set -u
cd "$(dirname "$0")"
P=${P:-4194304} M=${M:-2000}
LOCAL_DIR=${LOCAL_DIR:-/dev/shm}
RADOS=${RADOS:-rados}
export BENCH_POOL=${BENCH_POOL:-h5bench}
for r in ${RANKS:-1 4 8 16}; do
    for m in ${MODES:-vfdsh vfd mpio fpp}; do
        export BENCH_NS=bench-$$-$m-$r
        case $m in
            vfd) N=/b/vp ;; vfdsh) N=/b/vpsh ;; vol) N=vp ;; *) N=$LOCAL_DIR/h5bench-vp ;;
        esac
        ./run.sh "$m" "$r" "$P" "$M" "$N" 2>&1 | grep -E "^(vfdsh|vfd|vol|mpio|fpp) |FAIL|abort" | head -2
        $RADOS -p "$BENCH_POOL" -N "$BENCH_NS" ls 2>/dev/null | xargs -r -n 100 $RADOS -p "$BENCH_POOL" -N "$BENCH_NS" rm
        rm -f "$LOCAL_DIR"/h5bench-vp*
    done
done
