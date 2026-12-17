import sys, numpy as np, h5py
if sys.argv[1] == "write":       # exit with a writable file open, data still pending
    f = h5py.File("/demo/leftopen.h5", "w")
    d = f.create_dataset("x", data=np.arange(4_000_000, dtype="i8"), chunks=(100_000,))
    f.attrs["note"] = "left open"
    print("exiting with the file open")
else:
    with h5py.File("/demo/leftopen.h5", "r") as f:
        x = f["x"][:]
        print("reopened:", x.shape, "ok" if (x == np.arange(4_000_000)).all() else "MISMATCH", f.attrs["note"])
