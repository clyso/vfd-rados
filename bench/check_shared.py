"""Read a file vpic_bench wrote in a shared mode, serially through h5py, and
check every value: python3 check_shared.py NAME PARTICLES_PER_RANK RANKS.

Copyright (c) 2026 Clyso Technologies Inc.
SPDX-License-Identifier: Apache-2.0
"""
import sys, numpy as np, h5py
n_rank, ranks = int(sys.argv[2]), int(sys.argv[3])
with h5py.File(sys.argv[1], "r") as f:
    i = np.arange(n_rank * ranks, dtype=np.uint64)
    ok = True
    for d, name in enumerate(["id1", "id2", "x", "y", "z", "px", "py", "pz"]):
        v = f[name][:]
        if d < 2:
            want = ((i * np.uint64(2654435761) + np.uint64(d)) & np.uint64(0xffffffff)).astype(np.uint32).view(np.int32)
        else:
            want = ((i % np.uint64(100003)).astype(np.float32) * np.float32(0.5) + np.float32(d))
        bad = int((v != want).sum())
        ok &= bad == 0
        print(f"{name}: {v.shape[0]} values, {bad} wrong")
    print("serial h5py read of the parallel-written file:", "OK" if ok else "MISMATCH")
