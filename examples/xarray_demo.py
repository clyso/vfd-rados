"""h5py and xarray on h5fd-rados: run with the driver selected, e.g.

  HDF5_PLUGIN_PATH=build HDF5_DRIVER=rados HDF5_DRIVER_CONFIG=pool=hdf5 \\
      python3 examples/xarray_demo.py

Copyright (c) 2026 Clyso Technologies Inc.
SPDX-License-Identifier: Apache-2.0
"""
import time, numpy as np, h5py, xarray as xr, pandas as pd

# 1. plain h5py: groups, chunked + compressed datasets, attributes, resize
t = time.time()
with h5py.File("demo/sim.h5", "w") as f:
    g = f.create_group("run1")
    g.attrs["model"] = "toy"
    d = g.create_dataset("temperature", shape=(0, 512, 512), maxshape=(None, 512, 512),
                         chunks=(1, 512, 512), dtype="f4", compression="gzip", compression_opts=1)
    for step in range(32):                       # append one time step at a time
        d.resize(step + 1, axis=0)
        d[step] = np.full((512, 512), step, "f4") + np.random.default_rng(step).random((512, 512), "f4")
print(f"h5py write 32 steps x 1 MiB (gzip): {time.time()-t:.2f} s")

with h5py.File("demo/sim.h5", "r+") as f:      # in-place update of one step
    f["run1/temperature"][7] = -1.0
with h5py.File("demo/sim.h5", "r") as f:
    d = f["run1/temperature"]
    print("h5py read: shape", d.shape, "step7 mean", float(d[7].mean()), "step31 mean %.3f" % float(d[31].mean()),
          "attr", f["run1"].attrs["model"])

# 2. xarray / netCDF-4 through h5netcdf, which sits on h5py
t = time.time()
times = pd.date_range("2026-01-01", periods=365)
ds = xr.Dataset(
    {"t2m": (("time", "lat", "lon"), np.random.default_rng(0).normal(280, 10, (365, 90, 180)).astype("f4"))},
    coords={"time": times, "lat": np.linspace(-89, 89, 90), "lon": np.linspace(-179, 179, 180)},
    attrs={"title": "synthetic 2 m temperature"})
ds.to_netcdf("/demo/climate.nc", engine="h5netcdf")
print(f"xarray to_netcdf ({ds.nbytes/2**20:.0f} MiB): {time.time()-t:.2f} s")
t = time.time()
back = xr.open_dataset("/demo/climate.nc", engine="h5netcdf")
jan = back.t2m.sel(time="2026-01").mean().item()
print(f"xarray open + January mean {jan:.3f} K: {time.time()-t:.2f} s; identical:", bool((back.t2m.values == ds.t2m.values).all()))
