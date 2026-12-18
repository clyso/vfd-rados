"""h5py (and, if installed, xarray) through h5fd-rados.

Copyright (c) 2026 Clyso Technologies Inc.
SPDX-License-Identifier: Apache-2.0

Run by tests/python_test.sh, which sets HDF5_DRIVER and friends. h5py must
be built against the same HDF5 the driver was built against.
"""
import subprocess
import sys

import h5py
import numpy as np

fails = 0


def check(desc, cond, detail=""):
    global fails
    print(("ok   " if cond else "FAIL ") + desc + ("" if cond else f"\n     {detail}"))
    fails += 0 if cond else 1


def child(code):
    r = subprocess.run([sys.executable, "-c", "import h5py, numpy as np\n" + code],
                       capture_output=True, text=True, timeout=300)
    return r.returncode, (r.stdout + r.stderr).strip()


# 1. groups, chunked + compressed data, resize, attributes, in-place update
with h5py.File("py/sim.h5", "w") as f:
    g = f.create_group("run1")
    g.attrs["model"] = "toy"
    d = g.create_dataset("t", shape=(0, 256, 256), maxshape=(None, 256, 256), chunks=(1, 256, 256),
                         dtype="f4", compression="gzip", compression_opts=1)
    for step in range(16):
        d.resize(step + 1, axis=0)
        d[step] = np.full((256, 256), step, "f4")
with h5py.File("py/sim.h5", "r+") as f:
    f["run1/t"][7] = -1.0
with h5py.File("py/sim.h5", "r") as f:
    t = f["run1/t"]
    check("h5py round trip: shape", t.shape == (16, 256, 256), t.shape)
    check("h5py round trip: values", float(t[3].mean()) == 3.0 and float(t[7].mean()) == -1.0)
    check("h5py round trip: attribute", f["run1"].attrs["model"] == "toy")

# 2. a process that exits with a file open read-only must exit cleanly
rc, out = child('f = h5py.File("py/sim.h5", "r"); print(f["run1/t"].shape)')
check("exit with a file open read-only", rc == 0, out)

# 3. ... and with a writable file open and data still pending: nothing lost
rc, out = child('f = h5py.File("/py/open.h5", "w")\n'
                'f.create_dataset("x", data=np.arange(2_000_000, dtype="i8"), chunks=(100_000,))\n'
                'f.attrs["note"] = "left open"')
check("exit with a writable file open", rc == 0, out)
with h5py.File("/py/open.h5", "r") as f:
    check("its data is all there after the exit", (f["x"][:] == np.arange(2_000_000)).all()
          and f.attrs["note"] == "left open")

# 4. xarray / netCDF-4 via h5netcdf, if installed
try:
    import pandas as pd
    import xarray as xr
    import h5netcdf  # noqa: F401
except ImportError:
    print("skip xarray (xarray, pandas or h5netcdf not installed)")
else:
    ds = xr.Dataset({"t2m": (("time", "lat", "lon"),
                             np.random.default_rng(0).normal(280, 10, (30, 45, 90)).astype("f4"))},
                    coords={"time": pd.date_range("2026-01-01", periods=30),
                            "lat": np.linspace(-88, 88, 45), "lon": np.linspace(-178, 178, 90)})
    ds.to_netcdf("/py/climate.nc", engine="h5netcdf")
    back = xr.open_dataset("/py/climate.nc", engine="h5netcdf")
    check("xarray to_netcdf + open_dataset", bool((back.t2m.values == ds.t2m.values).all()))
    back.close()

sys.exit(1 if fails else 0)
