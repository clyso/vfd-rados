#!/bin/bash
# run.sh MODE RANKS PARTICLES META NAME
. ~/mpienv/bin/activate
export CEPH_CONF=/home/h5rados/cluster/ceph.conf
export LD_LIBRARY_PATH=/home/h5rados/hdf5-par/lib:/build/wt/pr73475/build/lib
export HDF5_RADOS_CONF=$CEPH_CONF HDF5_RADOS_POOL=h5 HDF5_RADOS_ID=admin
export HDF5_PLUGIN_PATH=/home/h5rados/h5fd-rados/build-par HDF5_DRIVER_CONFIG=pool=h5
B=/home/h5rados/h5fd-rados/bench/vpic_bench; [ $1 = vol ] && B=${B}_vol
timeout ${TMO:-600} mpirun --oversubscribe -n $2 -x CEPH_CONF -x LD_LIBRARY_PATH -x HDF5_RADOS_CONF -x HDF5_RADOS_POOL -x HDF5_RADOS_ID -x HDF5_PLUGIN_PATH -x HDF5_DRIVER_CONFIG $B $1 $5 $3 $4 2>&1 | grep -vE "dangerous|^$"
