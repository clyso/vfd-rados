#!/bin/bash
cd ~/h5fd-rados/bench
export CEPH_CONF=/home/h5rados/cluster/ceph.conf LD_LIBRARY_PATH=/build/wt/pr73475/build/lib
purge() { timeout 300 /build/wt/pr73475/build/bin/rados -p h5 purge h5 --yes-i-really-really-mean-it >/dev/null 2>&1; rm -f /dev/shm/vp*; }
P=${P:-4194304}; M=${M:-2000}
purge
for r in 1 4 8 16; do
  for m in vfdsh vfd vol mpio fpp; do
    N=/dev/shm/vp; [ $m = vfd ] && N=/b/vp; [ $m = vfdsh ] && N=/b/vpsh; [ $m = vol ] && N=vp
    ./run.sh $m $r $P $M $N | grep -E "^(vfdsh|vfd|vol|mpio|fpp) |FAIL|abort" | head -2
    purge
  done
done
