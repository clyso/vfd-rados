# Common setup for the test scripts (sourced, not run).
#
# Copyright (c) 2026 Clyso Technologies Inc.
# SPDX-License-Identifier: Apache-2.0
#
# Needs a Ceph cluster to test against:
#   CEPH_CONF            its ceph.conf (keyring found as usual, or via it)
#   H5RADOS_TEST_POOL    a pool the client may write (default: h5rados-test)
#   BUILD                the build directory (default: ./build)
#   RADOS                the rados CLI (default: rados)
# Every run works in a RADOS namespace of its own and removes it at the end,
# so the tests never touch other data in the pool.
set -u
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD=$(cd "${BUILD:-$ROOT/build}" && pwd)
: "${CEPH_CONF:?set CEPH_CONF to the ceph.conf of the test cluster}"
export CEPH_CONF
for b in h5rados h5file h5rados_test libhdf5_vfd_rados.so; do
    [ -e "$BUILD/$b" ] || { echo "$BUILD/$b missing: build first (or set BUILD)" >&2; exit 2; }
done
POOL=${H5RADOS_TEST_POOL:-h5rados-test}
NS=${H5RADOS_TEST_NS:-t$$-$(date +%s)}
RADOS="${RADOS:-rados} -p $POOL -N $NS"
export HDF5_PLUGIN_PATH=$BUILD HDF5_DRIVER=rados HDF5_DRIVER_CONFIG="pool=$POOL,namespace=$NS"
export H5FD_RADOS_POOL=$POOL H5FD_RADOS_NAMESPACE=$NS
T="$BUILD/h5rados -p $POOL -N $NS"
F=$BUILD/h5file
export LC_ALL=C

if ! ${RADOS%% *} -p "$POOL" stat __h5rados_probe__ 2>&1 | grep -q "No such file"; then
    echo "cannot use pool $POOL (create it, or set H5RADOS_TEST_POOL): $(${RADOS%% *} -p "$POOL" stat __h5rados_probe__ 2>&1 | tail -1)" >&2
    exit 2
fi

fails=0
ok()   { echo "ok   $*"; }
fail() { echo "FAIL $*"; fails=$((fails + 1)); }
# expect DESCRIPTION WANT GOT
expect() {
    if [ "$2" == "$3" ]; then
        ok "$1"
    else
        fail "$1"
        echo "     want: $(printf %q "$2")"
        echo "     got:  $(printf %q "$3")"
    fi
}
# rc COMMAND...: its exit status, output discarded
rc() { "$@" >/dev/null 2>&1; echo $?; }
wipe_ns() { $RADOS ls 2>/dev/null | xargs -r -n 100 $RADOS rm 2>/dev/null; }
finish() {
    wipe_ns
    if [ "$fails" -eq 0 ]; then
        echo "PASS $(basename "$0")"
    else
        echo "FAILED $(basename "$0"): $fails check(s)"
        exit 1
    fi
}
