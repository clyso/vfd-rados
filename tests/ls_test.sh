#!/bin/bash
# End-to-end test of the index and the h5rados tool.
set -u
export CEPH_CONF=/home/h5rados/cluster/ceph.conf H5FD_RADOS_POOL=h5
L=/build/wt/pr73475/build/lib
export LD_LIBRARY_PATH=/home/h5rados/hdf5/lib:$L HDF5_PLUGIN_PATH=/home/h5rados/h5fd-rados/build HDF5_DRIVER=rados HDF5_DRIVER_CONFIG=pool=h5
T=/home/h5rados/h5fd-rados/build/h5rados
R="timeout 120 /build/wt/pr73475/build/bin/rados -p h5"
. ~/venv/bin/activate
$R purge h5 --yes-i-really-really-mean-it >/dev/null 2>&1
cd ~
echo "### make files: h5py demo (demo/sim.h5, /demo/climate.nc), leave_open, a nested run"
timeout 300 python h5fd-rados/tests/demo.py >/dev/null 2>&1 || echo DEMO FAILED
timeout 60 python h5fd-rados/tests/leave_open.py write >/dev/null 2>&1
for i in 1 2 3; do timeout 60 python -c "import h5py,numpy as np; h5py.File(\"runs/2026-12-17/step$i.h5\",\"w\").create_dataset(\"x\", data=np.arange(1000*$i))" 2>/dev/null; done
(cd h5fd-rados/bench; LD_LIBRARY_PATH=$L ./run.sh vfdsh 4 262144 0 /runs/2026-12-17/parallel4.h5 >/dev/null)
echo "### h5rados ls";             $T ls
echo "### h5rados ls -l demo";     $T ls -l demo
echo "### h5rados ls -R -l";       $T ls -R -l
echo "### h5rados ls runs/2026-12-17/"; $T ls runs/2026-12-17/
echo "### h5rados stat (parallel file, 4 ranks)"; $T stat runs/2026-12-17/parallel4.h5
echo "### get, then the stock HDF5 tools (no driver) on the copy"
$T get demo/climate.nc /tmp/h5r_climate.nc && (unset HDF5_DRIVER; timeout 60 ~/hdf5/bin/h5ls /tmp/h5r_climate.nc | head -3)
# h5dump prints the file name on line 1, and object references as in-memory
# addresses that change every run: compare everything else
cmp <(timeout 60 ~/hdf5/bin/h5dump -d /t2m /demo/climate.nc 2>/dev/null | tail -n +2 | grep -v "(DATASET [0-9]" | md5sum) <(unset HDF5_DRIVER; timeout 60 ~/hdf5/bin/h5dump -d /t2m /tmp/h5r_climate.nc | tail -n +2 | grep -v "(DATASET [0-9]" | md5sum) && echo "h5dump via driver == h5dump of the local copy (365x90x180 values)"
echo "### put a local file in, open it through the driver"
$T put -s 1M /tmp/h5r_climate.nc imported/climate.nc && timeout 60 python -c "import h5py; f=h5py.File(\"/imported/climate.nc\",\"r\"); print(\"opened via driver:\", list(f.keys()))" 2>&1 | grep -v dangerous
$T put /tmp/h5r_climate.nc imported/climate.nc; echo "put again without -f: rc=$?"
echo "### rm refuses an open (locked) file"
timeout 60 python -c "
import h5py, os, subprocess
f = h5py.File(\"/runs/2026-12-17/step1.h5\", \"r+\")
r = subprocess.run([\"$T\", \"rm\", \"runs/2026-12-17/step1.h5\"], capture_output=True, text=True)
print(\"rm while open: rc=%d %s\" % (r.returncode, r.stderr.strip()))
f.close()
" 2>&1 | grep -v dangerous
$T rm runs/2026-12-17/step1.h5 && echo "rm after close: ok"; $T ls runs/2026-12-17/
echo "### H5Fdelete through the driver drops the index entry"
timeout 60 python -c "import h5py; h5py.h5f" >/dev/null 2>&1
timeout 60 ~/hdf5/bin/h5delete runs/2026-12-17/step2.h5 2>/dev/null || timeout 60 python -c "
import ctypes; lib=ctypes.CDLL(\"/home/h5rados/hdf5/lib/libhdf5.so\"); lib.H5open(); print(\"H5Fdelete rc\", lib.H5Fdelete(b\"runs/2026-12-17/step2.h5\", ctypes.c_long(0)))" 2>&1 | grep -v dangerous
$T ls runs/2026-12-17/
echo "### lose the index, rebuild it"
for i in 0 1 2 3 4 5 6 7 8 9 a b c d e f; do $R rm h5rados.index.0$i 2>/dev/null; done; $T ls 2>&1 | head -2; $T reindex; $T ls -R
